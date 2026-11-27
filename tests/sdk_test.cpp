#include <catch2/catch_test_macros.hpp>

#include "Binding.hpp"
#include "cial/Engine.hpp"
#include "types/Class.hpp"
#include "types/Dictionary.hpp"

using namespace cial;

TEST_CASE("SDK reports compilation diagnostics and recovers after script exceptions", "[sdk]") {
    Engine engine;
    Common::Result invalid;
    auto ignored = engine.execute("var = ;", invalid, "xp3://scripts/broken.tjs");
    REQUIRE(invalid.isFailed());
    REQUIRE_FALSE(invalid.messages().empty());
    REQUIRE(invalid.messages()[0].source() == "xp3://scripts/broken.tjs");
    REQUIRE(engine.context().stackTop() == 0);

    Common::Result thrown;
    try {
        auto value = engine.execute("throw 123;", thrown);
        for(const auto &message : thrown.messages())
            INFO(message.message());
        REQUIRE_FALSE(thrown.isFailed());
        FAIL("throw must escape the host boundary");
    } catch(const vm::ScriptExceptionCarrier &exception) {
        REQUIRE(exception.value.asInteger().unwrap() == 123);
    }
    REQUIRE_FALSE(thrown.isFailed());
    REQUIRE(engine.context().stackTop() == 0);
    Common::Result valid;
    auto value = engine.execute("6 * 7", valid, "host://expression", true);
    REQUIRE_FALSE(valid.isFailed());
    REQUIRE(value->asInteger().unwrap() == 42);
}

TEST_CASE("SDK execution contexts retain declarations and their function receivers", "[sdk][gc]") {
    Engine engine;
    auto context = engine.runtime().create<Dictionary>();
    const Value receiver{ context.get() };
    Common::Result result;
    auto ignored = engine.execute("var answer = 41; function read() { return answer + 1; } var empty = null; "
                                  "property p { getter { return answer + 1; } setter(value) { answer = value - 1; } }",
                                  result, "host://context", false, receiver);
    REQUIRE_FALSE(result.isFailed());
    REQUIRE_FALSE(engine.context().global()->hasProp(engine.runtime().atomTable.intern("answer"_str)));
    engine.runtime().markSweep.collect([&] { engine.runtime().collectAllMark(); });
    const auto function = context->getProp(engine.runtime().atomTable.intern("read"_str));
    REQUIRE(engine.vm().callValue(function, 0, nullptr).asInteger().unwrap() == 42);
    Common::Result expression;
    auto answer = engine.execute("answer + 1", expression, "host://context-expression", true, receiver);
    REQUIRE_FALSE(expression.isFailed());
    REQUIRE(answer->asInteger().unwrap() == 42);
    engine.context().registerGlobal("isolated"_str, receiver);
    Common::Result property;
    auto propertyValue = engine.execute("isolated.p", property, "host://property", true);
    REQUIRE_FALSE(property.isFailed());
    REQUIRE(propertyValue->asInteger().unwrap() == 42);
    Common::Result setter;
    auto assigned = engine.execute("p = 51;", setter, "host://setter", false, receiver);
    REQUIRE_FALSE(setter.isFailed());
    REQUIRE(engine.vm().callValue(function, 0, nullptr).asInteger().unwrap() == 51);
}

TEST_CASE("SDK nested execution preserves thrown values and caller control flow", "[sdk][gc]") {
    Engine engine;
    engine.context().module("Host"_str).function("execute"_str, [&] {
        Common::Result result;
        return *engine.execute("throw 73;", result, "host://nested");
    });
    Common::Result result;
    auto value = engine.execute("var seen = 0; try { Host.execute(); seen = -1; } catch(e) { seen = e; }", result,
                                "host://outer");
    REQUIRE_FALSE(result.isFailed());
    REQUIRE(engine.vm().getGlobal<Integer>("seen"_str).get() == 73);
    REQUIRE(engine.context().stackTop() == 0);
}

TEST_CASE("GC traces null in class properties and native receivers", "[sdk][gc]") {
    Engine engine;
    auto native = engine.runtime().create<NativeFunction>(
        [](VM *, const Value &, size_t, Value *) { return Value{ Integer{ 42 } }; });
    native->setThisObj(Value{ static_cast<Object *>(nullptr) });
    Common::Result result;
    auto value = engine.execute("class C { var empty = null; } var c = new C(); c.empty = null;", result);
    REQUIRE_FALSE(result.isFailed());
    engine.runtime().markSweep.collect([&] { engine.runtime().collectAllMark(); });
    Common::Result expression;
    auto isNull = engine.execute("c.empty === null", expression, "host://after-gc", true);
    REQUIRE_FALSE(expression.isFailed());
    REQUIRE(isNull->asBool());
    REQUIRE(engine.vm().callValue(Value{ native.get() }, 0, nullptr).asInteger().unwrap() == 42);
}


TEST_CASE("SDK native base facets retain identity and survive collection", "[sdk][gc]") {
    Engine engine;
    Common::Result declaration;
    auto ignored = engine.execute("class C { var own = 3; function C() {} } var c = new C();", declaration);
    REQUIRE_FALSE(declaration.isFailed());
    Common::Result expression;
    auto instance = engine.execute("c", expression, "host://facet", true);
    REQUIRE_FALSE(expression.isFailed());
    auto *object = dynamic_cast<DataObject *>(instance->requireObject());
    REQUIRE(object);
    auto &runtime = engine.runtime();
    const auto external = runtime.atomTable.intern("external"_str);
    const auto own = runtime.atomTable.intern("own"_str);
    {
        auto facet = runtime.create<Dictionary>();
        facet->setProp(external, Value{ Integer{ 41 } });
        facet->setProp(own, Value{ Integer{ 99 } });
        object->setNativeBase(facet.get());
    }
    runtime.markSweep.collect([&] { runtime.collectAllMark(); });
    Common::Result read;
    auto value = engine.execute("c.external += 1;", read);
    REQUIRE_FALSE(read.isFailed());
    REQUIRE(object->nativeBase()->getProp(external).asInteger().unwrap() == 42);
    REQUIRE(object->getProp(own).asInteger().unwrap() == 3);
    REQUIRE(object->delProp(external));
    REQUIRE_FALSE(object->hasProp(external));
}


TEST_CASE("SDK native class bases may omit script field initializers", "[sdk]") {
    class HostBase final : public ClassObject {
    public:
        HostBase(ClassMeta *metadata, Runtime *runtime) : ClassObject(metadata, runtime) {}
        void call(vm::VMState &state, u32 result, size_t) override {
            auto *instance = state.curFrame()->thisData;
            if(!instance)
                throw std::runtime_error("Native base requires an instance");
            instance->setSuperClass(meta->className, this);
            state.regRef(static_cast<u16>(result)) = Value{ instance };
        }
        Value getProp(Atom name) override {
            if(name == meta->className)
                return Value{ this };
            return ClassObject::getProp(name);
        }
    };
    Engine engine;
    auto &runtime = engine.runtime();
    auto metadata = runtime.create<ClassMeta>(runtime.atomTable.intern("HostBase"_str), 0);
    auto base = runtime.create<HostBase>(metadata.get(), &runtime);
    engine.context().registerGlobal("HostBase"_str, Value{ base.get() });
    Common::Result result;
    auto ignored =
        engine.execute("class Child extends HostBase { var value = 42; function Child() { super.HostBase(); } }"
                       "var child = new Child();",
                       result);
    REQUIRE_FALSE(result.isFailed());
    Common::Result expression;
    auto value = engine.execute("child.value", expression, "host://native-base", true);
    REQUIRE_FALSE(expression.isFailed());
    REQUIRE(value->asInteger().unwrap() == 42);
    Common::Result check;
    auto inherited = engine.execute("child instanceof \"HostBase\"", check, "host://native-base", true);
    REQUIRE_FALSE(check.isFailed());
    REQUIRE(inherited->asBool());
}

TEST_CASE("SDK function receivers fall back to the global object for free names", "[sdk]") {
    Engine engine;
    Common::Result result;
    // 匿名函数没有声明期 global 绑定，等价于宿主导出给 Timer 的回调：
    // 以闭包对象自身为接收者调用时，裸标识符解析先查 this（函数对象），
    // 未命中必须回退 global，而不是抛 Object 基类的 "Not support"。
    auto ignored = engine.execute("var total = 0;", result);
    REQUIRE_FALSE(result.isFailed());
    Common::Result callback;
    auto function = engine.execute("(function() { total = total + 1; return total; })", callback,
                                   "host://receiver", true);
    REQUIRE_FALSE(callback.isFailed());
    REQUIRE(engine.vm().callValue(*function, 0, nullptr, *function).asInteger().unwrap() == 1);
    Common::Result expression;
    auto value = engine.execute("total", expression, "host://receiver", true);
    REQUIRE_FALSE(expression.isFailed());
    REQUIRE(value->asInteger().unwrap() == 1);
}

TEST_CASE("SDK parses comments inside loops after multi-line calls", "[sdk]") {
    const char *cases[] = {
        // japanese comment in loop
        R"(function f(select, left, i, self) {
  for (var i=0; i<selects.count;i++) {
    select.setPos(left + i * self.buttonWidth + ((self.buttonWidth - select.width) / 2),
                  left);
    // Ｙ座標が大きいほうが上、左にいるほうが上
    select.absolute = 3;
  }
})",
        // commented-out call with quotes and commas
        R"(function f(select, left, i, self) {
  for (var i=0; i<selects.count;i++) {
    select.setPos(left, left);
    //dm("表示:" + select.left  +"," + select.top);
    select.absolute = 3;
  }
})",
        // both comments exactly as in MapSelectLayer
        R"(function f(select, left, i, self) {
  for (var i=0; i<selects.count;i++) {
    var select = selects[i];
    select.setPos(left + i * self.buttonWidth + ((self.buttonWidth - select.width) / 2),
                  left);
    // Ｙ座標が大きいほうが上、左にいるほうが上
    select.absolute = 3;
    select.visible = true;
    //dm("表示:" + select.left  +"," + select.top);
  }
})",
    };
    for(auto *code : cases) {
        Engine engine;
        Common::Result result;
        auto ignored = engine.execute(code, result);
        INFO(code);
        for(const auto &message : result.messages())
            UNSCOPED_INFO(message.message());
        REQUIRE_FALSE(result.isFailed());
    }
}

TEST_CASE("SDK preserves call arguments when looking ahead across callback comments", "[sdk]") {
    const char *cases[] = {
        "f(0//\n);",
        "f(0/**/);",
        "f(function(){//\n});",
        "f(function(){/**/});",
        "f(function(){/* outer /* nested */ comment */});",
        "f(function(){\r\n\t// comment\r\n});",
        "f(function(){/**//**/return 42;}, 7);",
        "f(function(){return g(/**/function(){//\nreturn 42;});}, 7);",
    };
    for(const auto *code : cases) {
        Engine engine;
        Common::Result result;
        auto ignored = engine.execute("var calls = 0; function f(callback, extra) { calls++; }"
                                      "function g(callback) { return callback(); }",
                                      result);
        REQUIRE_FALSE(result.isFailed());
        Common::Result call;
        auto value = engine.execute(code, call, "host://callback-comments", false);
        INFO(code);
        for(const auto &message : call.messages())
            UNSCOPED_INFO(message.message());
        CHECK_FALSE(call.isFailed());
        if(!call.isFailed())
            REQUIRE(engine.vm().getGlobal<Integer>("calls"_str).get() == 1);
    }
}

TEST_CASE("SDK parses a class method mixing lookahead comments and omitted args", "[sdk]") {
    // Shape of a real KAG method: inline function argument, comments between
    // statements and a trailing scope argument.
    const char *code = R"(class B { }
class C extends B {
    function start(parent, absolute) {
        this.parent = parent;
        var posall = %[];
        for (var i=0; i<selects.count;i++) {
            var select = selects[i];
            if (posall[select.pos] === void) {
                posall[select.pos] = [];
            }
            posall[select.pos].add(select);
        }
        foreach(posall, function(posname,selects,posall,self) {

            var pos = self.positions[posname];
            if (pos !== void) {

                // adjust placement
                var left = pos.left - (selects.count * self.buttonWidth) / 2;
                for (var i=0; i<selects.count;i++) {
                    var select = selects[i];
                    select.setPos(left + i * self.buttonWidth + ((self.buttonWidth - select.width) / 2),
                                  pos.top - select.height / 2);
                    // comment inside the loop
                    select.absolute = pos.top * 1000 + select.left;
                    //dm("display:" + select.left  +"," + select.top);
                }
            }
        },this);
        visible = true;
    }
})";
    Engine engine;
    Common::Result result;
    auto ignored = engine.execute(code, result, "host://kag-method", false);
    for(const auto &message : result.messages())
        UNSCOPED_INFO(message.message());
    REQUIRE_FALSE(result.isFailed());
}

TEST_CASE("SDK calls any priority expression as a callee", "[sdk]") {
    Engine engine;
    Common::Result setup;
    auto ignored = engine.execute("var table = %[]; table[\"inc\"] = function(v) { return v + 1; };"
                                  "function make() { return function(v) { return v * 2; }; }",
                                  setup);
    REQUIRE_FALSE(setup.isFailed());
    Common::Result indexed;
    auto viaIndex = engine.execute("table[\"inc\"](41)", indexed, "host://callee-index", true);
    REQUIRE_FALSE(indexed.isFailed());
    REQUIRE(viaIndex->asInteger().unwrap() == 42);
    Common::Result chained;
    auto viaCall = engine.execute("make()(21)", chained, "host://callee-call", true);
    REQUIRE_FALSE(chained.isFailed());
    REQUIRE(viaCall->asInteger().unwrap() == 42);
}

TEST_CASE("SDK increments indexed elements", "[sdk]") {
    Engine engine;
    Common::Result setup;
    auto ignored = engine.execute("var slots = [1, 2]; var key = \"a\"; var map = %[]; map[key] = 5;", setup);
    REQUIRE_FALSE(setup.isFailed());
    Common::Result array;
    auto before = engine.execute("slots[1]++", array, "host://index-inc", true);
    REQUIRE_FALSE(array.isFailed());
    REQUIRE(before->asInteger().unwrap() == 2);
    Common::Result after;
    auto afterValue = engine.execute("slots[1]", after, "host://index-inc-read", true);
    REQUIRE_FALSE(after.isFailed());
    REQUIRE(afterValue->asInteger().unwrap() == 3);
    Common::Result dict;
    auto dictOld = engine.execute("++map[key]", dict, "host://index-inc-dict", true);
    for(const auto &message : dict.messages())
        UNSCOPED_INFO(message.message());
    REQUIRE_FALSE(dict.isFailed());
    REQUIRE(dictOld->asInteger().unwrap() == 6);
}

TEST_CASE("SDK accepts case labels after the default branch", "[sdk]") {
    Engine engine;
    Common::Result result;
    auto ignored = engine.execute("function pick(v) { switch(v) { default: ; case 1: return 1; case 2: return 2; } return 0; }",
                                  result);
    for(const auto &message : result.messages())
        UNSCOPED_INFO(message.message());
    REQUIRE_FALSE(result.isFailed());
    Common::Result one;
    auto first = engine.execute("pick(1)", one, "host://switch-one", true);
    REQUIRE_FALSE(one.isFailed());
    REQUIRE(first->asInteger().unwrap() == 1);
    Common::Result zero;
    auto fallback = engine.execute("pick(9)", zero, "host://switch-default", true);
    REQUIRE_FALSE(zero.isFailed());
    REQUIRE(fallback->asInteger().unwrap() == 0);
}

TEST_CASE("SDK parses class members initialized to void", "[sdk]") {
    Engine engine;
    Common::Result result;
    auto ignored = engine.execute("class H { var closeButton = void;"
                                  " function H() {}"
                                  " function drop() { invalidate closeButton if closeButton !== void; }"
                                  "}",
                                  result);
    for(const auto &message : result.messages())
        UNSCOPED_INFO(message.message());
    REQUIRE_FALSE(result.isFailed());
}

TEST_CASE("SDK supports the trailing if condition", "[sdk]") {
    Engine engine;
    Common::Result result;
    auto ignored = engine.execute("var hits = 0; var value = void; var closeButton = void;"
                                  "value = 7 if true;"
                                  "hits = 1 if false;"
                                  "invalidate value if value !== void;"
                                  "invalidate closeButton if closeButton !== void;",
                                  result);
    for(const auto &message : result.messages())
        UNSCOPED_INFO(message.message());
    REQUIRE_FALSE(result.isFailed());
    Common::Result assigned;
    auto kept = engine.execute("hits", assigned, "host://suffix-if", true);
    REQUIRE_FALSE(assigned.isFailed());
    REQUIRE(kept->asInteger().unwrap() == 0);
}

TEST_CASE("SDK ignores buffered comments between statements", "[sdk]") {
    Engine engine;
    Common::Result result;
    auto ignored = engine.execute(R"(function move(a, b) { return a + b; }
var total = move(1,
                 2);
// comment before the next statement
total = total + 1;)",
                                  result);
    for(const auto &message : result.messages())
        UNSCOPED_INFO(message.message());
    REQUIRE_FALSE(result.isFailed());
    Common::Result expression;
    auto value = engine.execute("total", expression, "host://buffered-comment", true);
    REQUIRE_FALSE(expression.isFailed());
    REQUIRE(value->asInteger().unwrap() == 4);
}

TEST_CASE("SDK evaluates the isvalid suffix on any expression", "[sdk]") {
    Engine engine;
    Common::Result result;
    auto ignored = engine.execute("var object = %[];", result);
    REQUIRE_FALSE(result.isFailed());
    Common::Result expression;
    // TJS2 VM_CHKINV: 非对象恒 true；对象按 IsValid。this isvalid 因此可用于
    // 判断成员宿主是否已失效。
    auto value = engine.execute("(object isvalid) && (1 isvalid)", expression, "host://isvalid", true);
    REQUIRE_FALSE(expression.isFailed());
    REQUIRE(value->asBool());
}

TEST_CASE("SDK parses nested dictionary literals with conditional values", "[sdk]") {
    const char *cases[] = {
        "var v = true; var d = %[ a: %[ b: 1 ] ];",
        "var v = true; var d = %[ a: %[ b: 1, c: 2 ] ];",
        "var v = true; var d = %[ a: 1, b: 2 ];",
        "var v = true; var d = %[ a: v ? 255 : 0 ];",
        "var v = true; var d = %[ a: %[ b: v ? 255 : 0 ] ];",
        "var v = true; var d = %[ a: %[ b: 1, c: v ? 255 : 0 ] ];",
        "var v = true; var d = %[ a: %[ h: 1, v: v ? 255 : 0, t: 3 ] ];",
    };
    for(auto *code : cases) {
        Engine engine;
        Common::Result result;
        auto ignored = engine.execute(code, result);
        INFO(code);
        for(const auto &message : result.messages())
            UNSCOPED_INFO(message.message());
        REQUIRE_FALSE(result.isFailed());
    }
}

TEST_CASE("SDK treats keywords after a dot as member names", "[sdk]") {
    Engine engine;
    Common::Result result;
    auto ignored = engine.execute("var holder = %[]; holder.class = \"toggle\";", result);
    for(const auto &message : result.messages())
        UNSCOPED_INFO(message.message());
    REQUIRE_FALSE(result.isFailed());
    Common::Result expression;
    auto value = engine.execute("holder.class", expression, "host://keyword-member", true);
    REQUIRE_FALSE(expression.isFailed());
    REQUIRE(value->asString().unwrap()->toStdStr() == "toggle");
}

TEST_CASE("SDK global member reads return void for missing names", "[sdk]") {
    Engine engine;
    Common::Result result;
    auto ignored = engine.execute("var present = 7;", result);
    REQUIRE_FALSE(result.isFailed());
    Common::Result expression;
    auto missing = engine.execute("global.absent", expression, "host://global-miss", true);
    REQUIRE_FALSE(expression.isFailed());
    REQUIRE(missing->isVoid());
    Common::Result probe;
    auto typeName = engine.execute("typeof global.absent", probe, "host://global-typeof", true);
    REQUIRE_FALSE(probe.isFailed());
    REQUIRE(typeName->asString().unwrap()->toStdStr() == "undefined");
    Common::Result present;
    auto value = engine.execute("global.present", present, "host://global-hit", true);
    REQUIRE_FALSE(present.isFailed());
    REQUIRE(value->asInteger().unwrap() == 7);
}

TEST_CASE("SDK dictionary index reads return void for missing keys", "[sdk]") {
    Engine engine;
    Common::Result result;
    auto ignored = engine.execute("var cache = %[]; cache[\"present\"] = 1;", result);
    REQUIRE_FALSE(result.isFailed());
    Common::Result expression;
    auto missing = engine.execute("cache[\"missing\"]", expression, "host://dict-miss", true);
    REQUIRE_FALSE(expression.isFailed());
    REQUIRE(missing->isVoid());
    Common::Result present;
    auto value = engine.execute("cache[\"present\"]", present, "host://dict-hit", true);
    REQUIRE_FALSE(present.isFailed());
    REQUIRE(value->asInteger().unwrap() == 1);
}

TEST_CASE("SDK deletes a bare identifier from its receiver scope", "[sdk]") {
    Engine engine;
    Common::Result result;
    auto context = engine.runtime().create<Dictionary>();
    const Value receiver{ context.get() };
    auto ignored = engine.execute("var temporary = 42;", result, "host://delete-setup", false, receiver);
    REQUIRE_FALSE(result.isFailed());
    const auto atom = engine.runtime().atomTable.intern("temporary"_str);
    REQUIRE(context->hasProp(atom));
    Common::Result expression;
    auto removed = engine.execute("delete temporary", expression, "host://delete", true, receiver);
    REQUIRE_FALSE(expression.isFailed());
    REQUIRE(removed->asBool());
    REQUIRE_FALSE(context->hasProp(atom));
}

TEST_CASE("SDK joins adjacent string literals like the TJS2 lexer", "[sdk]") {
    Engine engine;
    Common::Result result;
    auto ignored = engine.execute(R"(var text = "first "
                                  "second";)",
                                  result);
    REQUIRE_FALSE(result.isFailed());
    Common::Result expression;
    auto value = engine.execute("text", expression, "host://adjacent-strings", true);
    REQUIRE_FALSE(expression.isFailed());
    REQUIRE(value->asString().unwrap()->toStdStr() == "first second");
}

TEST_CASE("SDK prefix increment updates object and class members", "[sdk]") {
    Engine engine;
    Common::Result result;
    auto ignored = engine.execute("class Holder { var value = 5; function Holder() {} }"
                                  "var prefixed = new Holder();"
                                  "var postfixed = new Holder();",
                                  result);
    REQUIRE_FALSE(result.isFailed());
    Common::Result expression;
    auto incremented = engine.execute("++prefixed.value", expression, "host://prefix-member", true);
    REQUIRE_FALSE(expression.isFailed());
    REQUIRE(incremented->asInteger().unwrap() == 6);
    Common::Result old;
    auto before = engine.execute("postfixed.value++", old, "host://postfix-member", true);
    REQUIRE_FALSE(old.isFailed());
    REQUIRE(before->asInteger().unwrap() == 5);
    Common::Result final;
    auto after = engine.execute("postfixed.value", final, "host://member", true);
    REQUIRE_FALSE(final.isFailed());
    REQUIRE(after->asInteger().unwrap() == 6);
}

TEST_CASE("SDK parses a class member preceded by an inline block comment", "[sdk]") {
    Engine engine;
    Common::Result result;
    auto ignored = engine.execute("class K {"
                                  " /*C*/var a = 1;"
                                  " /*CS*/var b = 2;"
                                  " function K() {}"
                                  "}",
                                  result);
    for(const auto &message : result.messages())
        UNSCOPED_INFO(message.message() << " @" << message.location().start().line + 1);
    REQUIRE_FALSE(result.isFailed());
}

TEST_CASE("SDK parses getter and setter without parameter lists", "[sdk]") {
    // tjs.y: getter_def / setter_def allow "getter" variable_type directly.
    Engine engine;
    Common::Result result;
    auto ignored = engine.execute("class K {"
                                  " var _v = 1;"
                                  " property v {"
                                  "  getter { return _v; }"
                                  "  setter(x) { _v = x; }"
                                  " }"
                                  " function K() {}"
                                  "}"
                                  "var k = new K();",
                                  result);
    for(const auto &message : result.messages())
        UNSCOPED_INFO(message.message() << " @" << message.location().start().line + 1);
    REQUIRE_FALSE(result.isFailed());
}

TEST_CASE("SDK defines nested classes on the outer class object", "[sdk]") {
    Engine engine;
    Common::Result setup;
    auto ignored = engine.execute(R"(
class Base { var inherited = 2; function Base() {} }
class Outer {
    var marker = 1;
    function Outer() { marker = 3; }
    class Inner extends Base {
        var value = 40;
        function Inner(extra = 2) { super.Base(); value += extra; }
        property answer { getter { return value; } }
        function read() { return inherited + value; }
        class Leaf { var value = 7; function Leaf() {} }
    }
}
var innerClass = global.Outer.Inner;
var inner = new global.Outer.Inner();
var outer = new Outer();
var anotherOuter = new Outer();
var leaf = new global.Outer.Inner.Leaf();
)", setup, "host://nested-class", false);
    for(const auto &message : setup.messages())
        UNSCOPED_INFO(message.message());
    REQUIRE_FALSE(setup.isFailed());
    Common::Result check;
    auto value = engine.execute("inner.answer + inner.read() + leaf.value", check,
                                "host://nested-class-read", true);
    REQUIRE_FALSE(check.isFailed());
    REQUIRE(value->asInteger().unwrap() == 93);
    Common::Result identity;
    auto same = engine.execute("innerClass === global.Outer.Inner", identity,
                               "host://nested-class-identity", true);
    REQUIRE_FALSE(identity.isFailed());
    REQUIRE(same->asBool());
    Common::Result scope;
    auto absent = engine.execute("typeof global.Inner", scope, "host://nested-class-scope", true);
    REQUIRE_FALSE(scope.isFailed());
    REQUIRE(absent->asString().unwrap()->toStdStr() == "undefined");
}

TEST_CASE("SDK assigns a global through a guarded construction in a class method", "[sdk]") {
    // Initialize.tjs runs 'global.kag = new KAGWindow() if ...' at top level,
    // where KAGWindow is a script class extending a native class.
    Engine engine;
    Common::Result result;
    auto ignored = engine.execute("class Base { function Base() {} }"
                                  "class KAGWin extends Base { var created = 1; function KAGWin() { super.Base(); } }"
                                  "global.kag = new KAGWin() if typeof global.kag == \"undefined\";",
                                  result);
    for(const auto &message : result.messages())
        UNSCOPED_INFO(message.message() << " @" << message.location().start().line + 1);
    REQUIRE_FALSE(result.isFailed());
    Common::Result check;
    auto typeName = engine.execute("typeof global.kag", check, "host://guarded-class-new", true);
    REQUIRE_FALSE(check.isFailed());
    UNSCOPED_INFO("typeof global.kag = " << typeName->asString().unwrap()->toStdStr());
    REQUIRE(typeName->asString().unwrap()->toStdStr() == "Object");
    Common::Result member;
    auto created = engine.execute("global.kag.created", member, "host://guarded-class-member", true);
    REQUIRE_FALSE(member.isFailed());
    REQUIRE(created->asInteger().unwrap() == 1);
}

TEST_CASE("SDK reads an out-of-range array index as void", "[sdk]") {
    // TJS2 ARRAY_GET_VAL returns void past the end (tjsArray.cpp:1383-1390);
    // KAG probes arrays this way instead of comparing counts.
    Engine engine;
    Common::Result result;
    auto ignored = engine.execute("var a = [1, 2];", result);
    REQUIRE_FALSE(result.isFailed());
    // 成员探测（typeof 成员访问）对越界下标报 "undefined"，与缺失成员一致。
    Common::Result check;
    auto typeName = engine.execute("typeof a[5]", check, "host://array-oob", true);
    REQUIRE_FALSE(check.isFailed());
    REQUIRE(typeName->asString().unwrap()->toStdStr() == "undefined");
    // 越界下标读到 void，不抛异常（此前会中断脚本）。
    Common::Result read;
    auto value = engine.execute("a[5]", read, "host://array-oob-value", true);
    REQUIRE_FALSE(read.isFailed());
    REQUIRE(value->isVoid());
}

TEST_CASE("SDK runs a guarded construction with trailing if", "[sdk]") {
    // Initialize.tjs: global.kag = new KAGWindow() if typeof global.kag == "undefined";
    Engine engine;
    Common::Result result;
    auto ignored = engine.execute("class Thing { function Thing() { value = 3; } var value; }"
                                  "global.kag = new Thing() if typeof global.kag == \"undefined\";",
                                  result);
    for(const auto &message : result.messages())
        UNSCOPED_INFO(message.message() << " @" << message.location().start().line + 1);
    REQUIRE_FALSE(result.isFailed());
    Common::Result check;
    auto value = engine.execute("typeof global.kag", check, "host://guarded-new", true);
    REQUIRE_FALSE(check.isFailed());
    REQUIRE(value->asString().unwrap()->toStdStr() == "Object");
    Common::Result member;
    auto inner = engine.execute("global.kag.value", member, "host://guarded-new-value", true);
    REQUIRE_FALSE(member.isFailed());
    REQUIRE(inner->asInteger().unwrap() == 3);
}

TEST_CASE("SDK instantiates a nested class by its bare name", "[sdk]") {
    Engine engine;
    Common::Result result;
    auto ignored = engine.execute("class O {"
                                  " class I { function I(v) { value = v; } var value; }"
                                  " function O() {}"
                                  " function make(v) { var t = typeof I; return new I(v); }"
                                  "}"
                                  "var o = new O();",
                                  result);
    for(const auto &message : result.messages())
        UNSCOPED_INFO(message.message() << " @" << message.location().start().line + 1);
    REQUIRE_FALSE(result.isFailed());
    Common::Result check;
    try {
        auto instance = engine.execute("o.make(5)", check, "host://nested-bare-name", true);
        for(const auto &message : check.messages())
            UNSCOPED_INFO(message.message());
        REQUIRE_FALSE(check.isFailed());
        Common::Result valueCheck;
        auto value = engine.execute("o.make(5).value", valueCheck, "host://nested-bare-value", true);
        for(const auto &message : valueCheck.messages())
            UNSCOPED_INFO(message.message());
        REQUIRE_FALSE(valueCheck.isFailed());
        REQUIRE(value->asInteger().unwrap() == 5);
    } catch(const cial::vm::ScriptExceptionCarrier &carrier) {
        UNSCOPED_INFO("script threw: " << std::string(carrier.value.isString()
            ? carrier.value.asString().unwrap()->toStdStr() : "<non-string>"));
        throw;
    }
}

TEST_CASE("SDK reads back a dictionary entry stored through base class fields", "[sdk]") {
    // system.tjs: SystemRegistory stores into _map from a base method and
    // SystemManager.add reads it back through get(tag).
    Engine engine;
    Common::Result result;
    auto ignored = engine.execute("class Registry {"
                                  " var _map = %[];"
                                  " function Registry() {}"
                                  " function set(tag, value) { _map[tag.toLowerCase()] = value; }"
                                  " function get(tag) { return _map[tag.toLowerCase()]; }"
                                  "}"
                                  "class Manager extends Registry {"
                                  " function Manager() { super.Registry(); }"
                                  " function add(tag) { set(tag, []); var v = get(tag); v.add(1); return v.count; }"
                                  "}"
                                  "var m = new Manager();",
                                  result);
    for(const auto &message : result.messages())
        UNSCOPED_INFO(message.message() << " @" << message.location().start().line + 1);
    REQUIRE_FALSE(result.isFailed());
    Common::Result check;
    auto count = engine.execute("m.add(\"TAG\")", check, "host://base-field-map", true);
    for(const auto &message : check.messages())
        UNSCOPED_INFO(message.message());
    REQUIRE_FALSE(check.isFailed());
    REQUIRE(count->asInteger().unwrap() == 1);
}

TEST_CASE("SDK takes an indexed member reference with ampersand", "[sdk]") {
    // system.tjs: return hasDefined(name) ? &_object[name] : &dummyProp;
    Engine engine;
    Common::Result result;
    auto ignored = engine.execute("var _object = %[]; _object[\"k\"] = 7;"
                                  "var name = \"k\";"
                                  "var ref = &_object[name];",
                                  result);
    for(const auto &message : result.messages())
        UNSCOPED_INFO(message.message() << " @" << message.location().start().line + 1);
    REQUIRE_FALSE(result.isFailed());
    Common::Result check;
    auto value = engine.execute("ref", check, "host://amp-index", true);
    REQUIRE_FALSE(check.isFailed());
    REQUIRE(value->asInteger().unwrap() == 7);
}

TEST_CASE("SDK parses a function literal bound with incontextof in a ternary", "[sdk]") {
    // system.tjs:1525-1530 verbatim shape
    const char *code = R"(var hasDebugUtil = false;
property                         copyCurrentVoiceToClipBoard { getter {
	dm(                         "copyCurrentVoiceToClipBoard");
	return hasDebugUtil ? global.copyCurrentVoiceToClipBoard : function {
		global.Clipboard.asText = "failed";
	} incontextof global;
} })";
    Engine engine;
    Common::Result result;
    auto ignored = engine.execute(code, result);
    for(const auto &message : result.messages())
        UNSCOPED_INFO(message.message() << " @" << message.location().start().line + 1);
    REQUIRE_FALSE(result.isFailed());
}

TEST_CASE("SDK assigns through an ampersand bare identifier", "[sdk]") {
    // KAG's system.tjs: return (&execDialog = ret);
    Engine engine;
    Common::Result result;
    auto ignored = engine.execute("var slot = 1;"
                                  "function replace(v) { return (&slot = v); }"
                                  "var returned = replace(9);",
                                  result);
    for(const auto &message : result.messages())
        UNSCOPED_INFO(message.message() << " @" << message.location().start().line + 1);
    REQUIRE_FALSE(result.isFailed());
    Common::Result check;
    auto values = engine.execute("[slot, returned].join(\",\")", check, "host://raw-assign", true);
    REQUIRE_FALSE(check.isFailed());
    REQUIRE(values->asString().unwrap()->toStdStr() == "9,9");
}

TEST_CASE("SDK assigns to a getter-only property by replacing the member", "[sdk]") {
    // tjsObject.cpp: a property without a setter falls back to substitution.
    // KAG's YesNoDialogWindow extends Window and writes such members from its
    // constructor.
    Engine engine;
    Common::Result result;
    auto ignored = engine.execute("class K {"
                                  " var _readonly = 1;"
                                  " property ro { getter { return _readonly; } }"
                                  " function K() { ro = 5; }"
                                  "}"
                                  "var k = new K();",
                                  result);
    for(const auto &message : result.messages())
        UNSCOPED_INFO(message.message() << " @" << message.location().start().line + 1);
    REQUIRE_FALSE(result.isFailed());
    Common::Result check;
    auto after = engine.execute("k.ro", check, "host://readonly-prop", true);
    REQUIRE_FALSE(check.isFailed());
    REQUIRE(after->asInteger().unwrap() == 5);
}

TEST_CASE("SDK appends with Array.add and searches with Array.find", "[sdk]") {
    // KAG's Override.tjs: afterInitCallback.add(%[mode:"callback", callback:func]);
    Engine engine;
    Common::Result result;
    auto ignored = engine.execute("var list = [];"
                                  "var first = list.add(10);"
                                  "var second = list.add(20);"
                                  "var at = list.find(20);"
                                  "var missing = list.find(99);",
                                  result);
    for(const auto &message : result.messages())
        UNSCOPED_INFO(message.message() << " @" << message.location().start().line + 1);
    REQUIRE_FALSE(result.isFailed());
    Common::Result check;
    auto values = engine.execute("[first, second, at, missing, list.count].join(\",\")",
                                 check, "host://array-add-find", true);
    REQUIRE_FALSE(check.isFailed());
    REQUIRE(values->asString().unwrap()->toStdStr() == "0,1,1,-1,2");
}

TEST_CASE("SDK swaps variables inside statement-level expressions", "[sdk]") {
    // MainWindow: if (vert) iw <-> ih, pw <-> ph;
    Engine engine;
    Common::Result result;
    auto ignored = engine.execute("var iw = 1, ih = 2, pw = 3, ph = 4;"
                                  "var vert = true;"
                                  "if (vert) iw <-> ih, pw <-> ph;",
                                  result);
    for(const auto &message : result.messages())
        UNSCOPED_INFO(message.message() << " @" << message.location().start().line + 1);
    REQUIRE_FALSE(result.isFailed());
    Common::Result check;
    auto values = engine.execute("[iw, ih, pw, ph].join(\",\")", check, "host://swap", true);
    REQUIRE_FALSE(check.isFailed());
    REQUIRE(values->asString().unwrap()->toStdStr() == "2,1,4,3");
}

TEST_CASE("SDK deletes an indexed member by runtime key", "[sdk]") {
    // MessageLayer's clearSystemButtons does `delete dict[name]` inside foreach.
    Engine engine;
    Common::Result result;
    auto ignored = engine.execute("var dict = %[]; dict[\"a\"] = 1; dict[\"b\"] = 2;"
                                  "var name = \"a\";"
                                  "var removed = delete dict[name];",
                                  result);
    for(const auto &message : result.messages())
        UNSCOPED_INFO(message.message() << " @" << message.location().start().line + 1);
    REQUIRE_FALSE(result.isFailed());
    Common::Result check;
    auto remaining = engine.execute("dict.count", check, "host://delete-indexed", true);
    REQUIRE_FALSE(check.isFailed());
    REQUIRE(remaining->asInteger().unwrap() == 1);
}

TEST_CASE("SDK stores a function in a dictionary member", "[sdk]") {
    Engine engine;
    Common::Result result;
    auto ignored = engine.execute("var holder = %[];"
                                  "holder.callback = function (e) { return 1; };",
                                  result);
    for(const auto &message : result.messages())
        UNSCOPED_INFO(message.message());
    REQUIRE_FALSE(result.isFailed());
    Common::Result check;
    auto typeName = engine.execute("typeof holder.callback", check, "host://fn-member", true);
    REQUIRE_FALSE(check.isFailed());
    REQUIRE(typeName->asString().unwrap()->toStdStr() == "Object");
}

TEST_CASE("SDK calls a native method bound with incontextof", "[sdk]") {
    // KAG: (Dictionary.clear incontextof affineResolutions)()
    Engine engine;
    Common::Result setup;
    auto ignored = engine.execute("var target = %[]; target[\"k\"] = 1;", setup);
    REQUIRE_FALSE(setup.isFailed());
    Common::Result result;
    auto value = engine.execute("(Dictionary.clear incontextof target)()", result,
                                "host://incontextof-native", true);
    for(const auto &message : result.messages())
        UNSCOPED_INFO(message.message());
    REQUIRE_FALSE(result.isFailed());
    Common::Result size;
    auto remaining = engine.execute("target.count", size, "host://incontextof-native-count", true);
    REQUIRE_FALSE(size.isFailed());
    REQUIRE(remaining->asInteger().unwrap() == 0);
}

TEST_CASE("SDK parses a qualified base class expression", "[sdk]") {
    // tjs.y:464-477 的 class_extender 接受 expr_no_comma；KAG 写
    // `class BaseConductor extends global.BaseConductorExtendClass`。
    Engine engine;
    Common::Result result;
    auto ignored = engine.execute("class Root { }"
                                  "class Child extends global.Root { function Child() {} }",
                                  result);
    for(const auto &message : result.messages())
        UNSCOPED_INFO(message.message());
    REQUIRE_FALSE(result.isFailed());
}

TEST_CASE("SDK executes class body statements before guarded finalizers", "[sdk]") {
    // HistoryLayer.tjs: a class-body expression precedes the guarded finalizer.
    const char *code = R"(var initializations = 0;
class H {
    var wwFollowing = "a";
    var wwFollowingWeak = "b";
    wwFollowing += wwFollowingWeak;
    var after = wwFollowing;
    global.initializations++;
    var prevPageButton = void;
    var nextPageButton = void;
    var closeButton = void;
    function H() { this.after += "c"; }
    function finalize() {
        invalidate prevPageButton if prevPageButton !== void;
        invalidate nextPageButton if nextPageButton !== void;
        invalidate closeButton if closeButton !== void;
    }
}
var before = initializations;
var first = new H();
var second = new H();
first.finalize();
second.finalize();
var observed = [before, initializations, first.wwFollowing, first.after,
                second.wwFollowing, second.after].join(",");)";
    Engine engine;
    Common::Result result;
    auto ignored = engine.execute(code, result, "host://class-body-statement", false);
    for(const auto &message : result.messages())
        UNSCOPED_INFO(message.message());
    REQUIRE_FALSE(result.isFailed());
    Common::Result expression;
    auto observed = engine.execute("observed", expression, "host://class-body-result", true);
    REQUIRE_FALSE(expression.isFailed());
    REQUIRE(observed->asString().unwrap()->toStdStr() == "0,2,ab,abc,ab,abc");
}

TEST_CASE("SDK typeof distinguishes missing members from void slots", "[sdk]") {
    Engine engine;
    Common::Result result;
    auto value = engine.execute(R"((function() {
        var d = %[]; d.present = void;
        var key = "absent";
        var called = 0;
        class C {
            function C() {}
            property p { getter { global.probes++; return void; } }
        }
        global.probes = 0;
        var c = new C();
        var types = [typeof d[key], typeof d.present, typeof d.absent,
                     typeof void, typeof [], typeof function() {}, typeof c.p];
        return types.join(",") + ":" + probes;
    })())", result, "host://typeof-members", true);
    for(const auto &message : result.messages()) UNSCOPED_INFO(message.message());
    REQUIRE_FALSE(result.isFailed());
    REQUIRE(value->asString().unwrap()->toStdStr() == "undefined,void,undefined,void,Object,Object,void:1");
}

TEST_CASE("SDK registry initializes missing hook arrays and resolves nested aliases", "[sdk]") {
    Engine engine;
    Common::Result result;
    auto value = engine.execute(R"((function() {
        class Registry {
            var map = %[];
            class Alias { var target; function Alias(t) { target = t; } }
            function Registry() {}
            function set(t,v) { map[t] = v; }
            function alias(t,to) { map[t] = new Alias(to); }
            function get(t) { while(map[t] instanceof "Alias") t = map[t].target; return map[t]; }
            function defined(t) { return typeof map[t] !== "undefined"; }
        }
        class Hooks extends Registry {
            function Hooks() { super.Registry(); }
            function add(t,fn) { set(t, []) if(!defined(t)); var a = get(t); a.add(fn); }
        }
        var h = new Hooks(); h.add("start", 7); h.alias("alias", "start");
        return h.get("alias")[0];
    })())", result, "host://registry-alias", true);
    for(const auto &message : result.messages()) UNSCOPED_INFO(message.message());
    REQUIRE_FALSE(result.isFailed());
    REQUIRE(value->asInteger().unwrap() == 7);
}

TEST_CASE("SDK propagates constructor exceptions across nested native calls", "[sdk]") {
    Engine engine;
    Common::Result result;
    bool threw = false;
    try {
        auto value = engine.execute("class C { function C() { throw \"constructor-fault\"; } }"
                                    "var c = new C(); global.afterConstructor = 1;", result);
    } catch(const vm::ScriptExceptionCarrier &error) {
        threw = true;
        REQUIRE(error.value.asString().unwrap()->toStdStr() == "constructor-fault");
    }
    REQUIRE(threw);
    REQUIRE(engine.context().stackTop() == 0);
    Common::Result caught;
    auto value = engine.execute("(function() { var n = 0; try { new C(); n = 1; }"
                                "catch(e) { n = 2; } return n; })()", caught, "host://ctor-catch", true);
    REQUIRE_FALSE(caught.isFailed());
    REQUIRE(value->asInteger().unwrap() == 2);
}

TEST_CASE("SDK default constructor arguments preserve caller registers", "[sdk]") {
    Engine engine;
    Common::Result result;
    auto value = engine.execute(R"((function() {
        class Base { function Base(a=1,b=2,c=3,d=4) {} }
        class Child extends Base { function Child() { super.Base(); } }
        function ordinary() {
            var kept = "sentinel";
            new Base(); new Base();
            return kept;
        }
        function derived() {
            var kept = "derived";
            new Child(); new Child();
            return kept;
        }
        return ordinary() + ":" + derived();
    })())", result, "host://default-ctor-registers", true);
    for(const auto &message : result.messages()) UNSCOPED_INFO(message.message());
    REQUIRE_FALSE(result.isFailed());
    REQUIRE(value->asString().unwrap()->toStdStr() == "sentinel:derived");
}

TEST_CASE("SDK resolves lexical super and inherited methods through three classes", "[sdk]") {
    Engine engine;
    Common::Result result;
    auto value = engine.execute(R"((function() {
        class Root {
            var n = 0;
            function Root() { n = 3; }
            function set(v) { n = v; }
            function read() { return n; }
        }
        class Middle extends Root {
            function Middle() { super.Root(); }
            function read() { return super.read() + 1; }
        }
        class Leaf extends Middle {
            function Leaf() { super.Middle(); set(5); }
            function total() { return read() + 1; }
        }
        var leaf = new Leaf();
        var bound = Leaf.read incontextof leaf;
        return [leaf.n, leaf.total(), bound(), typeof Leaf.read].join(",");
    })())", result, "host://three-level-super", true);
    for(const auto &message : result.messages()) UNSCOPED_INFO(message.message());
    REQUIRE_FALSE(result.isFailed());
    REQUIRE(value->asString().unwrap()->toStdStr() == "5,7,6,Object");
    engine.runtime().markSweep.collect([&] { engine.runtime().collectAllMark(); });
}

TEST_CASE("SDK nested storage constructor exceptions preserve caller control flow", "[sdk]") {
    struct Reader : TextStorageReader {
        TextStorage read(std::string_view, std::string_view, std::string_view) override {
            return {"virtual://constructors", R"(
                class Bad { function Bad() { order.add("bad"); throw "fault"; } }
                class Outer { function Outer() { order.add("outer"); new Bad(); order.add("unreachable-inner"); } }
                new Outer();
                order.add("unreachable-storage");
            )"};
        }
    };
    Engine engine;
    engine.setStorageReader(std::make_shared<Reader>());
    Common::Result result;
    auto value = engine.execute(R"((function() {
        global.order = [];
        try { Scripts.execStorage("constructors"); order.add("unreachable-caller"); }
        catch(e) { order.add("caught:" + e); }
        order.add("done");
        return order.join(",");
    })())", result, "host://constructor-boundaries", true);
    for(const auto &message : result.messages()) UNSCOPED_INFO(message.message());
    REQUIRE_FALSE(result.isFailed());
    REQUIRE(value->asString().unwrap()->toStdStr() == "outer,bad,caught:fault,done");
    REQUIRE(engine.context().stackTop() == 0);
}
