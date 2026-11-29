// Copyright (c) 2024/5/21 下午8:33
//
// /\  _` \   __          /\_ \  /\_ \
// \ \ \/\_\ /\_\     __  \//\ \ \//\ \      __      ___      __
//  \ \ \/_/_\/\ \  /'__`\  \ \ \  \ \ \   /'__`\  /' _ `\  /'_ `\
//   \ \ \L\ \\ \ \/\ \L\.\_ \_\ \_ \_\ \_/\ \L\.\_/\ \/\ \/\ \L\ \
//    \ \____/ \ \_\ \__/.\_\/\____\/\____\ \__/.\_\ \_\ \_\ \____ \
//     \/___/   \/_/\/__/\/_/\/____/\/____/\/__/\/_/\/_/\/_/\/___L\ \
//                                                            /\____
//                                                            \_/__/
//

#include "IRGenerator.hpp"

#include <ranges>

#include <fmt/format.h>

#include "common/Defer.hpp"
#include "runtime/Runtime.hpp"

#include "parser/ast/DeclNode.hpp"
#include "parser/ast/ExprNode.hpp"
#include "parser/ast/StmtNode.hpp"

#include "Instruction.hpp"
#include "types/Array.hpp"
#include "types/Dictionary.hpp"

namespace cial::inter {
    IRGenerator::IRGenerator(Common::Result &r, Runtime &rt, Common::SourceFile &sourceFile, ChunkOptimizer optimize) :
        _rt(rt), _sourceFile(sourceFile), _r(r), _optimize(optimize) {}

    void IRGenerator::storeGlobal(const Atom name, const Register value) {
        if(!_scriptContext) {
            _chunk->emit<DGlobal>(name, value);
            return;
        }
        const auto candidate = allocateRegister();
        // 声明路径可能刚把 value 放回空闲表，但该值仍是本条写入的输入。
        const auto receiver = candidate == value ? allocateRegister() : candidate;
        _chunk->emit<This>(receiver);
        _chunk->emit<DPropC>(receiver, name, value);
        freeRegister(receiver);
        if(candidate == value)
            freeRegister(candidate);
    }

    void IRGenerator::loadGlobal(const Atom name, const Register value) {
        if(_scriptContext)
            _chunk->emit<GThis>(name, value);
        else
            _chunk->emit<GGlobal>(name, value);
    }

    void IRGenerator::loadDeclarationContext(const Register value) {
        if(_scriptContext)
            _chunk->emit<This>(value);
        else
            _chunk->emit<Global>(value);
    }

    IRGenerator::~IRGenerator() = default;

    Opt<vm::Chunk> IRGenerator::parseAst(const syntax::AstNode *node, OptReg &optReg) {
        _rt.beginCompilation();
        DEFER { _rt.endCompilation(); };
        // 源码身份随 Chunk 携带（嵌套函数经各自的 parseAst 同样填充），
        // 运行期诊断据此定位；字节码转译产物不经过此处，保持为空
        _chunk->setSourceName(_sourceFile.sourceName());
        _chunk->setSourceSnapshot(_sourceFile.snapshot());
        if(node) {
            // 根节点兜底行记录：表达式求值入口（REPL/evalExpr）没有语句节点，
            // 若无此记录整个 chunk 将无行号可查；语句根因同位置去重不受影响
            _chunk->addLine(node->location);
            node->generateBytecode(this, optReg);
        }
        if(_r.isFailed())
            return {};
        _chunk->setRegCount(_regNextIndex);
        const auto chunk = std::move(_chunk);
        // 字节码由 VM 进入帧时按需生成。
        if(_optimize) {
            // 局部变量声明点 startPC 是优化前 pc：登记为锚点随压缩重映射后回填，
            // 否则反编译/调试按 pc 查名会错位（立即数融合等会删指令）
            auto &anchors = chunk->pcAnchors();
            anchors.clear();
            for(const auto &local : _localVars) {
                anchors.push_back(local.startPC.address());
                anchors.push_back(local.endPC.address());
            }
            _optimize(*chunk, optReg);
            // 锚点为 (start,end) 交错对；按对数回填（上限受 anchors 约束，
            // 旧按变量数上限在多变量时提前终止）
            for(size_t i = 0; i + 1 < anchors.size(); i += 2) {
                const auto varIndex = i / 2;
                if(varIndex >= _localVars.size())
                    break;
                _localVars[varIndex].startPC = Label{ anchors[i] };
                _localVars[varIndex].endPC = Label{ anchors[i + 1] };
            }
            anchors.clear();
        }

        _chunk = std::make_unique<vm::Chunk>();
        return vm::Chunk{ std::move(*chunk) };
    }

    bool IRGenerator::expectValue(const syntax::ExprNode *node, Register &ret) {
        // 哨兵寄存器（0xFFFF 不会被正常分配）：告知表达式生成器"调用方需要值"，
        // 后缀 ++/-- 据此决定是否发射旧值拷贝；语句链传入的空 OptReg 则不拷贝
        OptReg reg{ Register{ 0xFFFF } };
        node->generateBytecode(this, reg);

        if(!reg || reg->index() == 0xFFFF) {
            error("except a return value of expression", node->location);
            return false;
        }

        ret = *reg;
        return true;
    }

    void IRGenerator::generate(const syntax::ExprStmtNode *node, OptReg &optReg) {
        _chunk->addLine(node->location); // Rlc 行号（语句粒度）
        return node->expression->generateBytecode(this, optReg);
    }

    void IRGenerator::generate(const syntax::TryStmtNode *node, OptReg &optReg) {
        _chunk->addLine(node->location); // Rlc 行号（语句粒度）
        const auto tryStartIp = makeLabel(); // closed interval
        node->tryBlock->generateBytecode(this, optReg);

        const size_t jmpIdx = _chunk->emit<NOP>();

        const auto tryEndIp = makeLabel(); // open interval (same as catch start ip closed interval)

        if(node->catchErr) {
            beginScope();

            const Atom varName = getAtomFromToken(node->catchErr->token);
            const Register exValue = allocateRegister();
            addLocalVar(LocalVariable{ varName, exValue, tryEndIp });

            node->catchBlock->generateBytecode(this, optReg);
            _chunk->repl<Jmp>(jmpIdx, makeLabel());

            _chunk->addThrowHandler({ tryStartIp.address(), tryEndIp.address(), exValue.index() });
            endScope();
        } else {
            node->catchBlock->generateBytecode(this, optReg);
            _chunk->repl<Jmp>(jmpIdx, makeLabel());
            _chunk->addThrowHandler({ tryStartIp.address(), tryEndIp.address(), vm::ThrowHandler::exValueRegNone });
        }

        optReg = {};
    }

    void IRGenerator::generate(const syntax::ValueExprNode *node, OptReg &optReg) {
        auto dst = allocateRegister();
        genTokenValueLoadInst(dst, node->token);
        optReg = dst;
    }

    void IRGenerator::generate(const syntax::BinaryExprNode *node, OptReg &optReg) {
        using enum syntax::TokenType;

        // tjs.y:661 `A in B`：原版保留字，tjsInterCodeGen 无 T_IN 分支，整个节点
        // （含两侧操作数）不求值，结果寄存器为 void。行为对齐锁定，勿改成成员存在判断
        if(node->token.type() == In) {
            optReg = loadVoidReg();
            return;
        }

        if(node->token.type() == Dot) {
            Register reg1{ 0 };
            if(!expectValue(node->lhs, reg1))
                return;

            Register dst = allocateRegister();

            if(auto *identifier = dynamic_cast<const syntax::IdentifierExprNode *>(node->rhs); identifier) {
                // 成员名编译期 Atom 直引（跳过名字字符串寄存器与 dispatch 再 intern）
                _chunk->emit<GPropC>(reg1, getAtomFromToken(identifier->token), dst);
            } else {
                Register reg2{ 0 };
                if(!expectValue(node->rhs, reg2))
                    return;

                _chunk->emit<GProp>(reg1, reg2, dst);
            }
            optReg = dst;
            return;
        }

        if(node->token.type() == Swap) {
            // tjs.y: priority_expr "<->" priority_expr。两侧可为局部变量、全局名、
            // 成员或下标（KAG 写 `win.unknownHandler <-> hand;`）。
            // 求值顺序：先读左、再读右、然后写左、写右。
            struct Slot {
                bool local{ false };
                Register localReg{ 0 };
                Atom globalName{};
                bool isGlobal{ false };
                bool isMember{ false };
                Register objReg{ 0 };
                Atom memberName{};
                bool isIndex{ false };
                Register keyReg{ 0 };
            };
            auto isIdentifier = [](const syntax::ExprNode *n) {
                return dynamic_cast<const syntax::IdentifierExprNode *>(n) != nullptr;
            };
            auto prepare = [&](const syntax::ExprNode *expr, Slot &slot) -> bool {
                if(const auto *id = dynamic_cast<const syntax::IdentifierExprNode *>(expr)) {
                    const Atom name = getAtomFromToken(id->token);
                    if(const auto *var = resolveLocalVariable(name)) {
                        slot.local = true;
                        slot.localReg = var->reg;
                        return true;
                    }
                    slot.isGlobal = true;
                    slot.globalName = name;
                    return true;
                }
                if(const auto *member = dynamic_cast<const syntax::BinaryExprNode *>(expr);
                   member && member->token.type() == syntax::TokenType::Dot) {
                    const auto *name = dynamic_cast<const syntax::IdentifierExprNode *>(member->rhs);
                    if(!name)
                        return false;
                    slot.isMember = true;
                    slot.memberName = getAtomFromToken(name->token);
                    return expectValue(member->lhs, slot.objReg);
                }
                if(const auto *index = dynamic_cast<const syntax::IndexExprNode *>(expr)) {
                    slot.isIndex = true;
                    return expectValue(index->lhs, slot.objReg) && expectValue(index->index, slot.keyReg);
                }
                return false;
            };
            auto read = [&](Slot &slot, Register dst) {
                if(slot.local) {
                    _chunk->emit<DLocal>(slot.localReg, dst);
                } else if(slot.isGlobal) {
                    // 裸名按当前 this 解析（字段优先），未命中由 getThis 回落全局；
                    // 直接用 GGlobal 会漏掉实例字段（custom.tjs 的 `_page <-> v`）。
                    _chunk->emit<GThis>(slot.globalName, dst);
                } else if(slot.isMember) {
                    _chunk->emit<GPropC>(slot.objReg, slot.memberName, dst);
                } else {
                    _chunk->emit<GetIndex>(slot.objReg, slot.keyReg, dst);
                }
            };
            auto write = [&](Slot &slot, Register src) {
                if(slot.local) {
                    _chunk->emit<DLocal>(src, slot.localReg);
                } else if(slot.isGlobal) {
                    _chunk->emit<DThis>(slot.globalName, src);
                } else if(slot.isMember) {
                    _chunk->emit<DPropC>(slot.objReg, slot.memberName, src);
                } else {
                    _chunk->emit<SetIndex>(slot.objReg, slot.keyReg, src);
                }
            };
            auto release = [&](Slot &slot) {
                if(slot.isMember || slot.isIndex) {
                    freeRegister(slot.objReg);
                    if(slot.isIndex)
                        freeRegister(slot.keyReg);
                }
            };

            Slot leftSlot{}, rightSlot{};
            if(!prepare(node->lhs, leftSlot) || !prepare(node->rhs, rightSlot)) {
                error("swap expects assignable operands", node->location);
                return;
            }
            const auto leftValue = allocateRegister();
            const auto rightValue = allocateRegister();
            read(leftSlot, leftValue);
            read(rightSlot, rightValue);
            write(leftSlot, rightValue);
            write(rightSlot, leftValue);
            release(leftSlot);
            release(rightSlot);
            freeRegister(leftValue);
            freeRegister(rightValue);
            // tjs.y 的 swap 没有结果值；表达式上下文里给占位值，
            // 语句上下文（`a <-> b, c <-> d;`）不会观察它。
            if(optReg)
                optReg = allocateRegister();
            if(optReg)
                _chunk->emit<LoadImm>(*optReg, 0);
            return;
        }

        Register src1{ 0 };
        if(!expectValue(node->lhs, src1))
            return;

        // tjs.y：`||` / `&&` 短接求值，且结果是**操作数本身**而非布尔。
        // OR 在左值为真时跳过右侧，AND 在左值为假时跳过右侧。
        // 原先编译成 LOr/LAnd 位式求值，右侧副作用总被执行，KAG 的
        // `typeof x == "undefined" || !x` 这类守卫因此失效。
        if(node->token.type() == LogicalOr || node->token.type() == LogicalAnd) {
            const bool isOr = node->token.type() == LogicalOr;
            const auto dst = allocateRegister();
            _chunk->emit<DLocal>(src1, dst);
            _chunk->emit<Test>(dst);
            // OR 左值为真 → 跳过右侧；AND 左值为假 → 跳过右侧。
            const size_t skipRight = _chunk->emit<NOP>();
            Register src2{ 0 };
            if(!expectValue(node->rhs, src2))
                return;
            _chunk->emit<DLocal>(src2, dst);
            // 落点取在右侧代码之后：makeLabel 指向下一条待发射指令。
            const auto afterRight = makeLabel();
            if(isOr)
                _chunk->repl<JmpE>(skipRight, afterRight);
            else
                _chunk->repl<JmpNE>(skipRight, afterRight);
            freeRegister(src2);
            optReg = dst;
            return;
        }

        Register src2{ 0 };
        if(!expectValue(node->rhs, src2))
            return;

        if(node->token.type() == Comma) {
            optReg = src2;
            return;
        }

        if(node->token.type() == InContextOf) {
            _chunk->emit<ChgThis>(src1, src2);
            optReg = src1;
            return;
        }

        if(node->token.type() == Instanceof) {
            const auto dst = allocateRegister();
            _chunk->emit<DLocal>(src1, dst);
            _chunk->emit<ChkIns>(dst, src2);
            optReg = dst;
            return;
        }

        Register dst = allocateRegister();

        switch(node->token.type()) {
            case Equal:
                _chunk->emit<EQ>(src1, src2, dst);
                break;
            case NotEqual:
                _chunk->emit<NEQ>(src1, src2, dst);
                break;
            case DiscEqual:
                _chunk->emit<AbsEQ>(src1, src2, dst);
                break;
            case DiscNotEqual:
                _chunk->emit<AbsNEQ>(src1, src2, dst);
                break;
            case Gt:
                _chunk->emit<GT>(src1, src2, dst);
                break;
            case GtOrEqual:
                _chunk->emit<GE>(src1, src2, dst);
                break;
            case Lt:
                _chunk->emit<LT>(src1, src2, dst);
                break;
            case LtOrEqual:
                _chunk->emit<LE>(src1, src2, dst);
                break;
            case LogicalAnd:
                _chunk->emit<LAnd>(src1, src2, dst);
                break;
            case LogicalOr:
                _chunk->emit<LOr>(src1, src2, dst);
                break;
            case Plus:
                _chunk->emit<Add>(src1, src2, dst);
                break;
            case Minus:
                _chunk->emit<Sub>(src1, src2, dst);
                break;
            case Asterisk:
                _chunk->emit<Mul>(src1, src2, dst);
                break;
            case Slash:
                _chunk->emit<Div>(src1, src2, dst);
                break;
            case Backslash:
                _chunk->emit<Idiv>(src1, src2, dst);
                break;
            case Percent:
                _chunk->emit<Mod>(src1, src2, dst);
                break;
            case Chevron:
                _chunk->emit<BXor>(src1, src2, dst);
                break;
            case VertLine:
                _chunk->emit<BOr>(src1, src2, dst);
                break;
            case Ampersand:
                _chunk->emit<BAnd>(src1, src2, dst);
                break;
            case LArithShift:
                _chunk->emit<BlShift>(src1, src2, dst);
                break;
            case RArithShift:
                _chunk->emit<BrShift>(src1, src2, dst);
                break;
            case RBitShift:
                _chunk->emit<BurShift>(src1, src2, dst);
                break;
            default:
                error("unknow binary operator", node->location);
                return;
        }

        optReg = dst;
    }

    void IRGenerator::generate(const syntax::PrefixUnaryExprNode *node, OptReg &optReg) {
        if(node->token.type() == syntax::TokenType::Throw) {
            Register reg{};
            if(!expectValue(node->rhs, reg)) {
                return;
            }
            _chunk->emit<Throw>(reg);
            // optReg = reg;
            return;
        }

        if(node->token.type() == syntax::TokenType::New) {
            const bool wasInNewOperand = _inNewOperand;
            _inNewOperand = true;
            node->rhs->generateBytecode(this, optReg);
            _inNewOperand = wasInNewOperand;
            return;
        }

        Register dst = allocateRegister();

        switch(node->token.type()) {
            case syntax::TokenType::Exclamation:
                node->rhs->generateBytecode(this, optReg);
                _chunk->emit<LNot>(*optReg, dst);
                optReg = dst;
                break;
            case syntax::TokenType::Minus:
                node->rhs->generateBytecode(this, optReg);
                _chunk->emit<ChgSign>(*optReg, dst);
                optReg = dst;
                break;
            case syntax::TokenType::Invalidate:
                node->rhs->generateBytecode(this, optReg);
                _chunk->emit<DLocal>(*optReg, dst);
                _chunk->emit<Inv>(dst);
                optReg = dst;
                break;
            case syntax::TokenType::Isvalid: {
                Register reg{};
                if(!expectValue(node->rhs, reg)) {
                    return;
                }
                _chunk->emit<ChkInv>(reg, dst);
                optReg = dst;
                break;
            }
            case syntax::TokenType::Plus: {
                // 前缀 +:TJS 语义为"确保数值"——字符串转数值(+str5 == 5),
                // octet 无法转数值则报错(语料 test_variant 期望 +oct5 被 catch)。
                // ToNumber 保留整数/实数类型，严格相等与 typeof 可观察此区别
                Register reg{};
                if(!expectValue(node->rhs, reg)) {
                    return;
                }
                _chunk->emit<ToNumber>(reg, dst);
                freeRegister(reg);
                optReg = dst;
                break;
            }
            case syntax::TokenType::Tilde: {
                // ~x 降糖为 x ^ -1(整数按位取反),零新指令
                Register reg{};
                if(!expectValue(node->rhs, reg)) {
                    return;
                }
                Register neg1 = allocateRegister();
                _chunk->emit<LoadImm>(neg1, -1);
                _chunk->emit<BXor>(reg, neg1, dst);
                freeRegister(neg1);
                optReg = dst;
                break;
            }
            case syntax::TokenType::Typeof: {
                // 成员探测必须区分缺失槽位和已有的 void 值。
                Register objectReg{ 0 }, keyReg{ 0 };
                bool memberTypeof = false;
                if(const auto *index = dynamic_cast<const syntax::IndexExprNode *>(node->rhs)) {
                    if(!expectValue(index->lhs, objectReg) || !expectValue(index->index, keyReg))
                        return;
                    memberTypeof = true;
                } else if(const auto *member = dynamic_cast<const syntax::BinaryExprNode *>(node->rhs);
                          member && member->token.type() == syntax::TokenType::Dot) {
                    const auto *name = dynamic_cast<const syntax::IdentifierExprNode *>(member->rhs);
                    if(name) {
                        if(!expectValue(member->lhs, objectReg))
                            return;
                        keyReg = allocateRegister();
                        _chunk->emit<Load>(keyReg, _chunk->addConstant(getAtomFromToken(name->token)));
                        memberTypeof = true;
                    }
                }
                if(memberTypeof) {
                    _chunk->emit<TypeOfMember>(objectReg, keyReg, dst);
                    freeRegister(keyReg);
                    freeRegister(objectReg);
                    optReg = dst;
                    break;
                }
                Register reg{};
                if(!expectValue(node->rhs, reg)) {
                    return;
                }
                _chunk->emit<TypeOf>(reg, dst);
                optReg = dst;
                break;
            }
            case syntax::TokenType::Int: {
                Register reg{};
                if(!expectValue(node->rhs, reg)) {
                    return;
                }
                _chunk->emit<ToInt>(reg, dst);
                optReg = dst;
                break;
            }
            case syntax::TokenType::Real: {
                Register reg{};
                if(!expectValue(node->rhs, reg)) {
                    return;
                }
                _chunk->emit<ToReal>(reg, dst);
                optReg = dst;
                break;
            }
            case syntax::TokenType::String: {
                Register reg{};
                if(!expectValue(node->rhs, reg)) {
                    return;
                }
                _chunk->emit<ToString>(reg, dst);
                optReg = dst;
                break;
            }
            case syntax::TokenType::Increment:
            case syntax::TokenType::Decrement: {
                // 前缀 ++/--：表达式值为自增/自减后的新值
                const bool isIncrement = node->token.type() == syntax::TokenType::Increment;
                if(const auto *identifier = dynamic_cast<const syntax::IdentifierExprNode *>(node->rhs)) {
                    generateIncDec(getAtomFromToken(identifier->token), isIncrement, optReg);
                    break;
                }
                // obj.member++/--：旧版 INCGETP/SUBGETP 语义——getter 读旧值、
                // 加减、setter 写新值；前缀表达式值为新值。
                if(const auto *index = dynamic_cast<const syntax::IndexExprNode *>(node->rhs)) {
                    // obj[key]++/--：GetIndex 读、加减、SetIndex 写；前缀值为新值。
                    Register objReg{ 0 }, keyReg{ 0 };
                    if(!expectValue(index->lhs, objReg) || !expectValue(index->index, keyReg))
                        return;
                    Register curReg = allocateRegister();
                    _chunk->emit<GetIndex>(objReg, keyReg, curReg);
                    const Register one = allocateRegister();
                    _chunk->emit<LoadImm>(one, 1);
                    if(isIncrement)
                        _chunk->emit<Add>(one, curReg, dst);
                    else
                        _chunk->emit<Sub>(curReg, one, dst);
                    _chunk->emit<SetIndex>(objReg, keyReg, dst);
                    freeRegister(one);
                    freeRegister(curReg);
                    freeRegister(keyReg);
                    freeRegister(objReg);
                    optReg = dst;
                    break;
                }
                const auto *member = dynamic_cast<const syntax::BinaryExprNode *>(node->rhs);
                if(!member || member->token.type() != syntax::TokenType::Dot) {
                    error("prefix ++/-- expects identifier or member operand", node->location);
                    return;
                }
                const auto *memberName = dynamic_cast<const syntax::IdentifierExprNode *>(member->rhs);
                if(!memberName) {
                    error("prefix ++/-- member must be identifier", node->location);
                    return;
                }
                Register objectReg{ 0 };
                if(!expectValue(member->lhs, objectReg))
                    return;
                const Atom memberAtom = getAtomFromToken(memberName->token);
                Register currentReg = allocateRegister();
                _chunk->emit<GPropC>(objectReg, memberAtom, currentReg); // 触发 getter
                const Register one = allocateRegister();
                _chunk->emit<LoadImm>(one, 1);
                if(isIncrement) {
                    _chunk->emit<Add>(one, currentReg, dst);
                } else {
                    // 注意操作数顺序：成员 - 1，而非 1 - 成员
                    _chunk->emit<Sub>(currentReg, one, dst);
                }
                _chunk->emit<DPropC>(objectReg, memberAtom, dst); // 触发 setter（压帧 → Call）
                freeRegister(one);
                freeRegister(currentReg);
                freeRegister(objectReg);
                optReg = dst;
                break;
            }
            case syntax::TokenType::Sharp: {
                // #s：字符串首字符的字符码（旧版 VM_ASC）
                Register reg{};
                if(!expectValue(node->rhs, reg)) {
                    return;
                }
                _chunk->emit<Asc>(reg, dst);
                freeRegister(reg);
                optReg = dst;
                break;
            }
            case syntax::TokenType::Dollar: {
                // $n：字符码转 1 字符字符串（旧版 VM_CHR）
                Register reg{};
                if(!expectValue(node->rhs, reg)) {
                    return;
                }
                _chunk->emit<Chr>(reg, dst);
                freeRegister(reg);
                optReg = dst;
                break;
            }
            case syntax::TokenType::Delete: {
                // delete obj.member / delete identifier。
                // 旧版把裸标识符降糖为 this_proxy.member（顶层为 global.member）后
                // 走同一条删除路径（tjsInterCodeGen.cpp 的 stDelete this/global 分支），
                // 表达式值为是否删除成功。
                if(const auto *member = dynamic_cast<const syntax::BinaryExprNode *>(node->rhs);
                   member && member->token.type() == syntax::TokenType::Dot) {
                    Register objReg{};
                    if(!expectValue(member->lhs, objReg)) {
                        return;
                    }
                    const auto *identifierExpr = dynamic_cast<const syntax::IdentifierExprNode *>(member->rhs);
                    if(!identifierExpr) {
                        error("delete member must be identifier", node->location);
                        return;
                    }
                    // 成员名编译期 Atom 直引
                    _chunk->emit<DelPropC>(objReg, getAtomFromToken(identifierExpr->token), dst);
                    optReg = dst;
                    break;
                }
                if(const auto *identifier = dynamic_cast<const syntax::IdentifierExprNode *>(node->rhs)) {
                    const Atom identifierAtom = getAtomFromToken(identifier->token);
                    if(resolveLocalVariable(identifierAtom)) {
                        // 局部变量随作用域结束消失,无成员表可删;TJS2 同样不处理局部槽
                        _chunk->emit<LoadImm>(dst, 1);
                        optReg = dst;
                        break;
                    }
                    Register targetReg = allocateRegister();
                    if(isTopScope())
                        _chunk->emit<Global>(targetReg);
                    else
                        _chunk->emit<This>(targetReg);
                    _chunk->emit<DelPropC>(targetReg, identifierAtom, dst);
                    freeRegister(targetReg);
                    optReg = dst;
                    break;
                }
                if(const auto *index = dynamic_cast<const syntax::IndexExprNode *>(node->rhs)) {
                    // delete obj[key]：键在运行期求值，走 DelProp（成员名寄存器形态）。
                    // KAG 的 clearSystemButtons 用 delete dict[name] 清理按钮表。
                    Register objectReg{ 0 }, keyReg{ 0 };
                    if(!expectValue(index->lhs, objectReg) || !expectValue(index->index, keyReg))
                        return;
                    _chunk->emit<DelProp>(objectReg, keyReg, dst);
                    freeRegister(keyReg);
                    freeRegister(objectReg);
                    optReg = dst;
                    break;
                }
                error("delete expects member access or identifier", node->location);
                return;
            }
            case syntax::TokenType::Ampersand: {
                // &obj.member / &identifier（旧版 T_IGNOREPROP/GPDS）：取成员本体，
                // property 不触发 getter。
                // identifier 形态：局部变量直接拷值；否则 GRefRaw 走 this/global 槽位
                const syntax::Token *memberToken{};
                const syntax::ExprNode *objExpr{};
                if(const auto *identifier = dynamic_cast<const syntax::IdentifierExprNode *>(node->rhs)) {
                    const Atom identifierAtom = getAtomFromToken(identifier->token);
                    if(const auto variable = resolveLocalVariable(identifierAtom)) {
                        // 局部变量无 property 包装，本体即值
                        const Register dst2 = allocateRegister();
                        _chunk->emit<DLocal>(variable->reg, dst2);
                        optReg = dst2;
                        break;
                    }
                    _chunk->emit<GRefRaw>(identifierAtom, dst);
                    optReg = dst;
                    break;
                }
                if(const auto *member = dynamic_cast<const syntax::BinaryExprNode *>(node->rhs);
                   member && member->token.type() == syntax::TokenType::Dot) {
                    objExpr = member->lhs;
                    if(const auto *identifierExpr = dynamic_cast<const syntax::IdentifierExprNode *>(member->rhs)) {
                        memberToken = &identifierExpr->token;
                    } else {
                        error("'&' member must be identifier", node->location);
                        return;
                    }
                } else if(const auto *index = dynamic_cast<const syntax::IndexExprNode *>(node->rhs)) {
                    // &obj[key]：KAG 的 system.tjs 写 `? &_object[name] : &dummyProp`。
                    // 下标读取本身不触发 property getter 包装，语义与 & 一致。
                    Register objectReg{ 0 }, keyReg{ 0 };
                    if(!expectValue(index->lhs, objectReg) || !expectValue(index->index, keyReg))
                        return;
                    _chunk->emit<GetIndex>(objectReg, keyReg, dst);
                    freeRegister(keyReg);
                    freeRegister(objectReg);
                    optReg = dst;
                    break;
                } else {
                    error("'&' expects identifier or member access", node->location);
                    return;
                }

                Register objReg{};
                if(!expectValue(objExpr, objReg)) {
                    return;
                }

                _chunk->emit<GPropRawC>(objReg, getAtomFromToken(*memberToken), dst);
                freeRegister(objReg);
                optReg = dst;
                break;
            }
            case syntax::TokenType::Asterisk: {
                // *p（旧版 T_PROPACCESS/GETP）：强制属性访问读，调 getter
                Register reg{};
                if(!expectValue(node->rhs, reg)) {
                    return;
                }
                _chunk->emit<DerefGet>(reg, dst);
                freeRegister(reg);
                optReg = dst;
                break;
            }
            default:
                error("unknow prefix unary operator", node->location);
        }
    }


    void IRGenerator::generate(const syntax::SuffixUnaryExprNode *node, OptReg &optReg) {
        using enum syntax::TokenType;
        switch(node->token.type()) {
            case Exclamation: {
                // 后缀 `!` 即时求值（tjs.y priority_expr "!" → T_EVAL；原版 Eval）：
                // A 字符串化为 TJS 表达式编译执行；空串/非串原值不变
                Register src{};
                if(!expectValue(node->lhs, src)) {
                    return;
                }
                const Register dst = allocateRegister();
                _chunk->emit<EvalStr>(src, dst);
                optReg = dst;
                freeRegister(src);
                break;
            }
            case Isvalid: {
                Register src{};
                if(!expectValue(node->lhs, src)) {
                    return;
                }
                const auto dst = allocateRegister();
                _chunk->emit<ChkInv>(src, dst);
                optReg = dst;
                freeRegister(src);
                break;
            }
            case Increment:
            case Decrement: {
                if(const auto *expr = dynamic_cast<const syntax::IdentifierExprNode *>(node->lhs)) {
                    generateIncDec(getAtomFromToken(expr->token), node->token.type() == Increment, optReg,
                                   /*postfix=*/true);
                    return;
                }
                if(const auto *member = dynamic_cast<const syntax::BinaryExprNode *>(node->lhs);
                   member && member->token.type() == Dot) {
                    // obj.member++/--（旧版 INCGETP/SUBGETP 语义）：getter 读旧值 →
                    // 加减 → setter 写新值；表达式值为旧值（仅调用方需要时拷贝）
                    const auto *identifierExpr = dynamic_cast<const syntax::IdentifierExprNode *>(member->rhs);
                    if(!identifierExpr) {
                        error("suffix ++/-- member must be identifier", node->location);
                        return;
                    }
                    Register objReg{ 0 };
                    if(!expectValue(member->lhs, objReg))
                        return;
                    const Atom memberAtom = getAtomFromToken(identifierExpr->token);

                    Register curReg = allocateRegister();
                    _chunk->emit<GPropC>(objReg, memberAtom, curReg); // 触发 getter
                    Register oldReg{};
                    if(optReg) {
                        oldReg = allocateRegister();
                        _chunk->emit<DLocal>(curReg, oldReg);
                    }
                    const Register one = allocateRegister();
                    _chunk->emit<LoadImm>(one, 1);
                    const Register nv = allocateRegister();
                    if(node->token.type() == Increment) {
                        _chunk->emit<Add>(one, curReg, nv);
                    } else {
                        // 注意操作数顺序：变量 - 1
                        _chunk->emit<Sub>(curReg, one, nv);
                    }
                    _chunk->emit<DPropC>(objReg, memberAtom, nv); // 触发 setter（压帧 → Call）

                    freeRegister(one);
                    freeRegister(nv);
                    freeRegister(curReg);
                    freeRegister(objReg);
                    if(optReg)
                        optReg = oldReg;
                    return;
                }
                if(const auto *index = dynamic_cast<const syntax::IndexExprNode *>(node->lhs)) {
                    // obj[key]++/--：GetIndex 读旧值 → 加减 → SetIndex 写新值。
                    // 表达式值按 TJS2 后缀语义为旧值（调用方需要时才拷贝）。
                    Register objReg{ 0 }, keyReg{ 0 };
                    if(!expectValue(index->lhs, objReg) || !expectValue(index->index, keyReg))
                        return;
                    Register curReg = allocateRegister();
                    _chunk->emit<GetIndex>(objReg, keyReg, curReg);
                    Register oldReg{};
                    if(optReg) {
                        oldReg = allocateRegister();
                        _chunk->emit<DLocal>(curReg, oldReg);
                    }
                    const Register one = allocateRegister();
                    _chunk->emit<LoadImm>(one, 1);
                    const Register nv = allocateRegister();
                    if(node->token.type() == Increment)
                        _chunk->emit<Add>(one, curReg, nv);
                    else
                        _chunk->emit<Sub>(curReg, one, nv);
                    _chunk->emit<SetIndex>(objReg, keyReg, nv);

                    freeRegister(one);
                    freeRegister(nv);
                    freeRegister(curReg);
                    freeRegister(keyReg);
                    freeRegister(objReg);
                    if(optReg)
                        optReg = oldReg;
                    return;
                }
                error("current not support dot chain call", node->location);
                return;
            }
            default:
                error("unknow suffix unary operator", node->location);
        }
    }

    void IRGenerator::generateIncDec(const Atom identifier, const bool isIncrement, OptReg &optReg,
                                     const bool postfix) {
        // 后缀旧值拷贝仅在调用方需要表达式值时发射（语句上下文 optReg 为空，
        // i++; 不付拷贝成本）
        const bool needOld = postfix && static_cast<bool>(optReg);
        if(const auto variable = resolveLocalVariable(identifier)) {
            Register src2 = variable->reg;
            auto src1 = allocateRegister();
            Register dst = allocateRegister();
            Register oldReg{};
            if(needOld) {
                // TJS2 后缀语义：表达式值为自增/自减前的旧值
                oldReg = allocateRegister();
                _chunk->emit<DLocal>(src2, oldReg);
            }
            _chunk->emit<LoadImm>(src1, 1);
            if(isIncrement) {
                _chunk->emit<Add>(src1, src2, dst);
            } else {
                // 注意操作数顺序：变量 - 1，而非 1 - 变量
                _chunk->emit<Sub>(src2, src1, dst);
            }
            // 局部变量必须写回，否则 ++/-- 永远不生效
            _chunk->emit<DLocal>(dst, src2);
            freeRegister(src1);
            // 前缀表达式的结果就是 dst，必须由调用方持有到读走为止。
            // 无条件释放会让后续求值复用该寄存器（KAG 的
            // `grpMap[.groupTag] = .group = ++grp` 里 `.group` 的 with 接收者
            // 就把 ++grp 的新值寄存器覆盖成 MenuItem 实例）。
            if(postfix)
                freeRegister(dst);
            // 前缀值=新值 dst；后缀仅在需要时给出旧值
            if(needOld)
                optReg = oldReg;
            else if(postfix)
                optReg = {};
            else
                optReg = dst;
            return;
        }

        auto src1 = allocateRegister();
        auto src2 = allocateRegister();
        auto dst = allocateRegister();
        Register oldReg{};
        if(needOld) {
            oldReg = allocateRegister();
        }
        _chunk->emit<LoadImm>(src2, 1);
        if(isTopScope()) {
            // global maybe
            loadGlobal(identifier, src1);
            if(needOld) {
                _chunk->emit<DLocal>(src1, oldReg);
            }
            if(isIncrement) {
                _chunk->emit<Add>(src2, src1, dst);
            } else {
                // 注意操作数顺序：变量 - 1，而非 1 - 变量
                _chunk->emit<Sub>(src1, src2, dst);
            }
            storeGlobal(identifier, dst);
        } else {
            // find on context
            _chunk->emit<GThis>(identifier, src1);
            if(needOld) {
                _chunk->emit<DLocal>(src1, oldReg);
            }
            if(isIncrement) {
                _chunk->emit<Add>(src2, src1, dst);
            } else {
                // 注意操作数顺序：变量 - 1，而非 1 - 变量
                _chunk->emit<Sub>(src1, src2, dst);
            }
            _chunk->emit<DThis>(identifier, dst);
        }
        freeRegister(src2);
        // 同局部分支：前缀结果 dst 归调用方持有，只有后缀可立即释放。
        if(postfix)
            freeRegister(dst);
        if(needOld)
            optReg = oldReg;
        else if(postfix)
            optReg = {};
        else
            optReg = dst;
    }

    void IRGenerator::generate(const syntax::ProcCallExprNode *node, OptReg &optReg) {
        auto dst = allocateRegister();

        // super.<Name>(...)：给紧随调用的 MarkSuperCall，允许宿主把原生祖先类
        // 构造器就地初始化到当前实例；new X(...) 的同类调用不是 super 构造。
        bool superCtorCall = false;
        if(!_inNewOperand) {
            if(const auto *member = dynamic_cast<const syntax::BinaryExprNode *>(node->memberAccess);
               member && member->token.type() == syntax::TokenType::Dot) {
                if(const auto *base = dynamic_cast<const syntax::InternalIdentifierExprNode *>(member->lhs);
                   base && base->token.type() == syntax::TokenType::Super)
                    superCtorCall = true;
            }
        }

        // `...`：省略透传（旧版 argc=-1）——转发本帧实际实参
        const bool omitCall = std::any_of(node->arguments.begin(), node->arguments.end(), [](const auto *expr) {
            return dynamic_cast<const syntax::OmitArgExprNode *>(expr) != nullptr;
        });

        // `expr*` / 裸 `*`：展开调用（旧版 argc=-2 条目表）
        bool expandCall = false;
        if(!omitCall) {
            for(const auto *exprNode : node->arguments) {
                if(exprNode && dynamic_cast<const syntax::ExpandArgExprNode *>(exprNode)) {
                    expandCall = true;
                    break;
                }
            }
        }

        std::vector<Register> arguments{};
        Register memberReg{ 0 };
        if(!expectValue(node->memberAccess, memberReg)) {
            return;
        }

        Opt<Register> receiver;
        if(!omitCall && !expandCall && !_chunk->getInstVec().empty() &&
           _chunk->getInstVec().back()->opcode() == TacOpCode::GPropC) {
            const auto &get = *_chunk->getInstVec().back();
            if(get.getOp3() == memberReg) {
                const auto obj = get.getOp1().value<Register>();
                const auto atom = get.getOp2().value<Atom>();
                receiver = allocateRegister();
                _chunk->getInstVec().back() = std::make_unique<GMethodC>(obj, atom, memberReg, *receiver);
            }
        }

        if(omitCall) {
            freeRegister(memberReg);
            if(superCtorCall)
                _chunk->emit<MarkSuperCall>();
            _chunk->emitRaw<CallOmit>(dst, memberReg);
            optReg = dst;
            return;
        }

        if(expandCall) {
            using FatEntry = std::pair<u8, Register>;
            Vec<FatEntry> entries{};
            for(const auto *exprNode : node->arguments) {
                if(!exprNode) {
                    // 缺位实参：void 常量寄存器（Normal）
                    entries.emplace_back(0, loadVoidReg());
                    continue;
                }
                if(const auto *expand = dynamic_cast<const syntax::ExpandArgExprNode *>(exprNode)) {
                    if(expand->inner) {
                        Register reg{ 0 };
                        if(!expectValue(expand->inner, reg)) {
                            return;
                        }
                        entries.emplace_back(1, reg); // fatExpand：展开 Array 元素
                    } else {
                        entries.emplace_back(2, Register{ 0 }); // fatUnnamedExpand
                    }
                    continue;
                }
                Register reg{ 0 };
                if(!expectValue(exprNode, reg)) {
                    return;
                }
                entries.emplace_back(0, reg); // fatNormal
            }
            freeRegister(memberReg);
            if(superCtorCall)
                _chunk->emit<MarkSuperCall>();
            _chunk->emitRaw<CallExpand>(dst, memberReg, Integer{ unnamedArgBase }, std::move(entries));
            optReg = dst;
            return;
        }

        std::vector<Register> argRegs{};
        for(const auto *exprNode : node->arguments) {
            if(!exprNode) {
                argRegs.push_back(loadVoidReg()); // 缺位实参：void 常量寄存器
            } else {
                Register reg{ 0 };
                if(!expectValue(exprNode, reg)) {
                    return;
                }
                argRegs.push_back(reg);
            }
        }
        freeRegister(memberReg);
        if(superCtorCall)
            _chunk->emit<MarkSuperCall>();
        // 变长实参单指令调用（消逐参 Push 派发；语义等价）
        if(receiver) {
            _chunk->emitRaw<CallMethodV>(dst, memberReg, static_cast<Integer>(node->arguments.size()),
                                         std::move(argRegs), *receiver);
            freeRegister(*receiver);
        } else {
            _chunk->emitRaw<CallV>(dst, memberReg, static_cast<Integer>(node->arguments.size()), std::move(argRegs));
        }
        optReg = dst;
    }

    // `...` / `*` 只在调用实参表内合法（ProcCall 生成时已特判降为
    // CallOmit/CallExpand）；单独到达此处即语法位置错误
    void IRGenerator::generate(const syntax::OmitArgExprNode *node, OptReg &optReg) {
        error("`...` is only allowed in a call argument list", node->location);
    }

    void IRGenerator::generate(const syntax::ExpandArgExprNode *node, OptReg &optReg) {
        error("`*` expand is only allowed in a call argument list", node->location);
    }

    void IRGenerator::generate(const syntax::AssignExprNode *node, OptReg &optReg) {
        if(const auto *expr = dynamic_cast<const syntax::IdentifierExprNode *>(node->lhs)) {
            const Atom identifier = getAtomFromToken(expr->token);

            Register src{ 0 };
            if(!expectValue(node->rhs, src))
                return;

            if(const auto variable = resolveLocalVariable(identifier)) {
                // 局部变量赋值：写回局部槽后，表达式值必须是被赋的临时寄存器，
                // 不能把局部变量自身的寄存器当成可释放的表达式值返回。否则
                // for 的 step（i++, x += fw）或调用实参位置在消费表达式值后
                // freeRegister 会释放 x 的局部槽，后续临时值复用该槽把 x 覆盖成
                // 对象（真实游戏 GdiPlusFontApp.drawText 的 x-sx 即此）。
                _chunk->emit<DLocal>(src, variable->reg);
                if(optReg) {
                    optReg = src; // 调用方需要值：临时寄存器归调用方持有
                } else {
                    freeRegister(src);
                    optReg = {};
                }
                return;
            }

            if(isTopScope()) {
                // global maybe
                storeGlobal(identifier, src);
            } else {
                // find on context
                _chunk->emit<DThis>(identifier, src);
            }

            optReg = src;
            return;
        }

        if(const auto *expr = dynamic_cast<const syntax::BinaryExprNode *>(node->lhs)) {
            Register src{ 0 };
            if(!expectValue(node->rhs, src))
                return;

            if(expr->token.type() == syntax::TokenType::Dot) {
                Register lhsR{ 0 };
                if(!expectValue(expr->lhs, lhsR))
                    return;

                if(const auto *identifierExpr = dynamic_cast<const syntax::IdentifierExprNode *>(expr->rhs)) {
                    // 成员名编译期 Atom 直引
                    _chunk->emit<DPropC>(lhsR, getAtomFromToken(identifierExpr->token), src);

                    optReg = src;
                    return;
                }
            }
        }

        if(const auto *expr = dynamic_cast<const syntax::PrefixUnaryExprNode *>(node->lhs);
           expr && expr->token.type() == syntax::TokenType::Asterisk) {
            // *p = v（旧版 SETP）：通过 property 引用写，调 setter
            Register propReg{ 0 };
            if(!expectValue(expr->rhs, propReg))
                return;

            Register src{ 0 };
            if(!expectValue(node->rhs, src))
                return;

            _chunk->emit<DerefSet>(propReg, src);
            freeRegister(propReg);
            // src 是赋值表达式的值；由调用方持有，不能提前释放。
            optReg = src;
            return;
        }

        if(const auto *expr = dynamic_cast<const syntax::PrefixUnaryExprNode *>(node->lhs);
           expr && expr->token.type() == syntax::TokenType::Ampersand) {
            // &identifier = v（旧版 SPDS 的裸名形态）：把值写进本作用域槽位，
            // 不触发 property setter。KAG 的 system.tjs 用
            // `return (&execDialog = ret);` 替换只读 getter 背后的槽。
            if(const auto *identifier = dynamic_cast<const syntax::IdentifierExprNode *>(expr->rhs)) {
                const Atom name = getAtomFromToken(identifier->token);
                Register src{ 0 };
                if(!expectValue(node->rhs, src))
                    return;
                if(const auto variable = resolveLocalVariable(name)) {
                    _chunk->emit<DLocal>(src, variable->reg);
                } else {
                    Register targetReg{ 0 };
                    if(isTopScope())
                        _chunk->emit<Global>(targetReg);
                    else
                        _chunk->emit<This>(targetReg);
                    _chunk->emit<DPropRawC>(targetReg, name, src);
                    freeRegister(targetReg);
                }
                // src 是赋值表达式的值；由调用方持有，不能提前释放。
                optReg = src;
                return;
            }
            // &obj.member = v（旧版 SPDS）：绕过 setter 直接写槽位（注册 property 引用）
            const auto *member = dynamic_cast<const syntax::BinaryExprNode *>(expr->rhs);
            if(!member || member->token.type() != syntax::TokenType::Dot ||
               !dynamic_cast<const syntax::IdentifierExprNode *>(member->rhs)) {
                error("'&' assignment expects member access lhs", node->location);
                return;
            }
            Register objReg{ 0 };
            if(!expectValue(member->lhs, objReg))
                return;
            Register src{ 0 };
            if(!expectValue(node->rhs, src))
                return;
            _chunk->emit<DPropRawC>(
                objReg, getAtomFromToken(dynamic_cast<const syntax::IdentifierExprNode *>(member->rhs)->token), src);
            freeRegister(objReg);
            // src 是赋值表达式的值；由调用方持有，不能提前释放。
            optReg = src;
            return;
        }

        if(const auto *expr = dynamic_cast<const syntax::IndexExprNode *>(node->lhs)) {
            // a[i] = v：下标写（数组越界自动扩展/字典键写入，SetIndex 分派）
            Register objReg{ 0 };
            if(!expectValue(expr->lhs, objReg))
                return;
            Register idxReg{ 0 };
            if(!expectValue(expr->index, idxReg))
                return;
            Register src{ 0 };
            if(!expectValue(node->rhs, src))
                return;
            _chunk->emit<SetIndex>(objReg, idxReg, src);
            freeRegister(idxReg);
            freeRegister(objReg);
            // src 是赋值表达式的值；先交给调用方，不能在这里释放，
            // 否则外层 `var local = obj[i] = expr` 会读到被复用/覆写的寄存器，
            // 得到 void（KAG 的 `var mask = win[tag] = new Layer(...)`）。
            optReg = src;
            return;
        }

        error("isn't support assign operator", node->location);
    }

    void IRGenerator::generate(const syntax::FunctionExprNode *node, OptReg &optReg) {
        auto funReg = allocateRegister();
        auto *funcMeta = generateFuncMeta(node->parameters, node->body);

        if(!funcMeta) {
            error("generate chunk failed with function expr", node->location);
            return;
        }

        _chunk->emit<Load>(funReg, _chunk->addConstant(funcMeta));

        optReg = funReg;
    }

    void IRGenerator::generate(const syntax::PropertyDeclNode *node, OptReg &) {
        FuncMeta *setFuncMeta{};
        if(node->setter)
            setFuncMeta = generateFuncMeta(node->setter->parameters, node->setter->body);

        FuncMeta *getFuncMeta{};
        if(node->getter)
            getFuncMeta = generateFuncMeta(node->getter->parameters, node->getter->body);

        auto *propMeta = _rt.createCompilationObject<PropMeta>(setFuncMeta, getFuncMeta);

        const auto identifier = getAtomFromToken(node->token);

        auto propReg = allocateRegister();
        _chunk->emit<Load>(propReg, _chunk->addConstant(propMeta));

        if(isTopScope()) {
            // 声明注册替换属性对象本体；普通 DGlobal 会误调用旧属性的 setter。
            const auto globalReg = allocateRegister();
            loadDeclarationContext(globalReg);
            _chunk->emit<ChgThis>(propReg, globalReg);
            _chunk->emit<DPropRawC>(globalReg, identifier, propReg);
            freeRegister(globalReg);
            freeRegister(propReg);
            return;
        }

        addLocalVar(LocalVariable{ identifier, propReg, makeLabel() });
    }

    void IRGenerator::generate(const syntax::VarDeclNode *node, OptReg &) {
        _chunk->addLine(node->location); // Rlc 行号（语句粒度）
        const auto identifier = getAtomFromToken(node->token);

        DEFER {
            OptReg reg;
            if(node->next)
                node->next->generateBytecode(this, reg);
        };

        // can init
        if(node->rhs) {
            Register src{ 0 };
            if(!expectValue(node->rhs, src))
                return;

            if(isTopScope()) {
                // 先写入再释放：storeGlobal 仍要读 src，提前 freeRegister 会让
                // 后续求值复用该寄存器，把刚算出的初值覆盖掉。
                storeGlobal(identifier, src);
                freeRegister(src);
                return;
            }

            // already have this variable, in same scope
            if(const auto variable = resolveCurrentLocalVariable(identifier)) {
                _chunk->emit<DLocal>(src, variable->reg);
                freeRegister(src);
                return;
            }

            // not found but can init
            if(_empty && src == *_empty) {
                const auto local = allocateRegister();
                _chunk->emit<DLocal>(src, local);
                src = local;
            }
            addLocalVar(LocalVariable{ identifier, src, makeLabel() });
            return;
        }

        // global
        if(isTopScope()) {
            storeGlobal(identifier, loadVoidReg());
            return;
        }

        if(const auto variable = resolveCurrentLocalVariable(identifier)) {
            _chunk->emit<Load>(variable->reg, ConstIdx{ 0 });
            return;
        }

        // not found and can't init
        // 每个未初始化局部变量必须持有独立寄存器并实体化 void：
        // 共享 loadVoidReg() 会让 var a, b, c; 别名同一槽位，后续赋值互相覆盖
        const Register voidReg = allocateRegister();
        _chunk->emit<Load>(voidReg, ConstIdx{ 0 });
        addLocalVar(LocalVariable{ identifier, voidReg, makeLabel() });
    }

    void IRGenerator::generate(const syntax::FunctionDeclNode *node, OptReg &) {
        _chunk->addLine(node->location); // Rlc 行号（语句粒度）
        auto funReg = allocateRegister();
        auto *funcMeta = generateFuncMeta(node->parameters, node->body);

        if(!funcMeta) {
            error("generate chunk failed with function declaration", node->location);
            return;
        }

        const auto identifier = getAtomFromToken(node->token);
        funcMeta->name = identifier;
        _chunk->emit<Load>(funReg, _chunk->addConstant(funcMeta));

        if(isTopScope()) {
            // 顶层声明的函数以 global 作 objthis（TJS2 闭包捕获声明处 objthis，
            // tjsInterCodeExec.cpp:3023 同语义）：回调经 VM::callValue 调用时
            // Function::call 的显式绑定优先于 fallbackThis/callerThis 继承。
            const Register globalReg = allocateRegister();
            loadDeclarationContext(globalReg);
            _chunk->emit<ChgThis>(funReg, globalReg);
            freeRegister(globalReg);
            freeRegister(funReg);
            storeGlobal(identifier, funReg);
            return;
        }

        addLocalVar(LocalVariable{ identifier, funReg, makeLabel() });
    }


    void IRGenerator::generate(const syntax::ClassDeclNode *node, OptReg &) {
        _chunk->addLine(node->location); // Rlc 行号（语句粒度）
        const auto identifier = getAtomFromToken(node->token);

        auto classReg = allocateRegister();
        auto *classMeta = _rt.createCompilationObject<ClassMeta>(identifier, 0);
        _chunk->emit<Load>(classReg, _chunk->addConstant(classMeta));

        // class is always global in current design
        storeGlobal(identifier, classReg);

        generateClass(node, classMeta, classReg);
        freeRegister(classReg);
    }

    void IRGenerator::generateClass(const syntax::ClassDeclNode *node, ClassMeta *classMeta, Register classReg) {
        const auto identifier = getAtomFromToken(node->token);
        beginScope();

        // 成员注册按源码位置排序：AST 把类体拆成声明与语句的多个向量，
        // 源序在 AST 层被拆散（IRGen 原先按 方法→property→var 分组注册）。
        // 成员枚举顺序脚本可观察（成员枚举/反编译渲染），对齐 TJS2 按源码序注册；
        // 字段初始化（initDefaultVal）的发射顺序随之变为源码序
        enum class MemberKind : u8 { Method, Prop, Var, Statement, Class };
        struct MemberOrder {
            u32 line{};
            u32 column{};
            MemberKind kind{};
            size_t index{};
        };
        Vec<MemberOrder> memberOrder;
        for(size_t i = 0; i < node->funcDeclVec.size(); ++i)
            memberOrder.push_back({ node->funcDeclVec[i]->location.start().line,
                                    node->funcDeclVec[i]->location.start().column, MemberKind::Method, i });
        for(size_t i = 0; i < node->propertyDeclVec.size(); ++i)
            memberOrder.push_back({ node->propertyDeclVec[i]->location.start().line,
                                    node->propertyDeclVec[i]->location.start().column, MemberKind::Prop, i });
        for(size_t i = 0; i < node->varDeclVec.size(); ++i)
            memberOrder.push_back({ node->varDeclVec[i]->location.start().line,
                                    node->varDeclVec[i]->location.start().column, MemberKind::Var, i });
        for(size_t i = 0; i < node->statements.size(); ++i)
            memberOrder.push_back({ node->statements[i]->location.start().line,
                                    node->statements[i]->location.start().column, MemberKind::Statement, i });
        for(size_t i = 0; i < node->nestedClasses.size(); ++i)
            memberOrder.push_back({ node->nestedClasses[i]->location.start().line,
                                    node->nestedClasses[i]->location.start().column, MemberKind::Class, i });
        std::sort(memberOrder.begin(), memberOrder.end(), [](const MemberOrder &a, const MemberOrder &b) {
            return a.line != b.line ? a.line < b.line : a.column < b.column;
        });

        auto gen = IRGenerator{ _r, _rt, _sourceFile, _optimize };
        gen.makeVirtualGlobalScope();
        gen.useScriptContext(); // 类体的裸名字解析和赋值以正在初始化的实例为接收者。

        for(const auto &order : memberOrder) {
            switch(order.kind) {
                case MemberKind::Class: {
                    const auto *nested = node->nestedClasses[order.index];
                    const auto name = getAtomFromToken(nested->token);
                    const auto nestedReg = allocateRegister();
                    auto *nestedMeta = _rt.createCompilationObject<ClassMeta>(name, 0);
                    // 定义期登记到外层类对象：脚本用 global.Outer.Inner 访问。
                    _chunk->addLine(nested->location);
                    _chunk->emit<Load>(nestedReg, _chunk->addConstant(nestedMeta));
                    _chunk->emit<DPropC>(classReg, name, nestedReg);
                    generateClass(nested, nestedMeta, nestedReg);
                    // 同时登记到实例：TJS2 的类体是普通 block，嵌套类在类体
                    // 作用域内可按裸名访问（`new _AliasItem_(...)`）。
                    // 用 DPropC 显式写实例槽位：DThis 会先把 this 槽位当 property
                    // 处理，嵌套类是普通值，需要的是直接赋值。
                    const auto instanceReg = gen.allocateRegister();
                    const auto instanceClassReg = gen.allocateRegister();
                    gen._chunk->emit<Load>(instanceClassReg, gen._chunk->addConstant(nestedMeta));
                    gen._chunk->emit<This>(instanceReg);
                    gen._chunk->emit<DPropC>(instanceReg, name, instanceClassReg);
                    gen.freeRegister(instanceClassReg);
                    gen.freeRegister(instanceReg);
                    freeRegister(nestedReg);
                    if(_r.isFailed())
                        return;
                    break;
                }
                case MemberKind::Statement: {
                    // TJS2 的 class_def 是 block：类体语句在**类定义时**对类作用域
                    // 求值一次。encyclopedia.tjs 的 `with (KAGWindow) {...}` 依赖它；
                    // 放在实例初始化里会让永不实例化的类丢掉这些副作用。
                    OptReg ignoreReg{};
                    node->statements[order.index]->generateBytecode(this, ignoreReg);
                    if(_r.isFailed())
                        return;
                    break;
                }
                case MemberKind::Method: {
                    const auto *funcDeclNode = node->funcDeclVec[order.index];
                    const auto funName = getAtomFromToken(funcDeclNode->token);
                    const auto funcMeta = generateFuncMeta(funcDeclNode->parameters, funcDeclNode->body);

                    if(!funcMeta) {
                        error("generate chunk failed with class function declaration", node->location);
                        return;
                    }
                    funcMeta->ownerClass = classMeta;
                    classMeta->setMember(MemberShapeMeta{ .name = funName, .isMethod = true },
                                         ClassFieldMeta{ funcMeta });
                    break;
                }
                case MemberKind::Prop: {
                    const auto *propertyDeclNode = node->propertyDeclVec[order.index];
                    FuncMeta *setFuncMeta{};
                    if(propertyDeclNode->setter)
                        setFuncMeta =
                            generateFuncMeta(propertyDeclNode->setter->parameters, propertyDeclNode->setter->body);

                    FuncMeta *getFuncMeta{};
                    if(propertyDeclNode->getter)
                        getFuncMeta =
                            generateFuncMeta(propertyDeclNode->getter->parameters, propertyDeclNode->getter->body);

                    if(setFuncMeta)
                        setFuncMeta->ownerClass = classMeta;
                    if(getFuncMeta)
                        getFuncMeta->ownerClass = classMeta;
                    auto *propMeta = _rt.createCompilationObject<PropMeta>(setFuncMeta, getFuncMeta);

                    const auto varName = getAtomFromToken(propertyDeclNode->token);

                    classMeta->setMember(MemberShapeMeta{ .name = varName, .isProp = true },
                                         ClassFieldMeta{ propMeta });
                    break;
                }
                case MemberKind::Var: {
                    const auto *varDeclNode = node->varDeclVec[order.index];
                    const auto varName = getAtomFromToken(varDeclNode->token);

                    // can init
                    if(varDeclNode->rhs) {
                        Register defaultVarReg{ 0 };
                        if(!gen.expectValue(varDeclNode->rhs, defaultVarReg)) {
                            return;
                        }
                        gen._chunk->emit<DThis>(varName, defaultVarReg);
                    }

                    classMeta->setMember(MemberShapeMeta{ .name = varName, .isVar = true }, ClassFieldMeta{});
                    break;
                }
            }
        }

        for(const auto *ext : node->extends) {
            const auto parentName = getAtomFromToken(ext->token);
            classMeta->extends.push_back(parentName);
            // TJS2 在**类定义期**解析基类名：`class B extends A` 会立即读取 A
            // 并建立 SuperClassGetter 链。KAG 的 Initialize.tjs 把 KAGPlugin 等
            // 系统类声明成惰性 property，首次读取才加载对应脚本；只在 new 时
            // 才查全局会让这里的 extends 取到 void，随后真正的构造调用失败。
            // 这里在定义点读一次，保持惰性加载的触发时机与 TJS2 一致。
            {
                const auto probeReg = allocateRegister();
                _chunk->emit<GGlobal>(parentName, probeReg);
                freeRegister(probeReg);
            }
        }

        {
            OptReg ignoreReg{};
            auto funChunk = gen.parseAst(nullptr, ignoreReg);
            if(!funChunk) {
                return; // parseAst(nullptr) 不应失败,防御性判空(空 Opt 解引用是 UB)
            }

            auto *chunk = _rt.createCompilationObject<vm::Chunk>(std::move(*funChunk));
            auto *initFuncMeta = _rt.createCompilationObject<FuncMeta>(0, chunk, std::move(gen._localVars));
            initFuncMeta->ownerClass = classMeta;
            classMeta->initDefaultVal = initFuncMeta;
        }

        {
            auto gen = IRGenerator{ _r, _rt, _sourceFile, _optimize };
            gen.makeVirtualGlobalScope();

            // must init var in begin state
            if(node->constructor) {
                // 与 generateFuncMeta 相同：实参按位置落入帧寄存器，
                // 默认参数守卫在全部参数分配后发射
                Vec<std::pair<Register, const syntax::ExprNode *>> defaultParams{};
                bool hasCollapse = false;
                u32 collapseBase = 0;
                Register collapseReg{ 0 };
                {
                    u32 paramIndex = 0;
                    for(const auto &param : node->constructor->parameters) {
                        const auto varName = param.name.type() == syntax::TokenType::None
                            ? _rt.atomTable.intern(String{})
                            : getAtomFromToken(param.name);
                        const Register paramReg = gen.allocateRegister();
                        if(param.collapse) {
                            hasCollapse = true;
                            collapseBase = paramIndex;
                            collapseReg = paramReg;
                        }
                        gen.addLocalVar(LocalVariable{ varName, paramReg, gen.makeLabel() });
                        if(param.defaultValue)
                            defaultParams.emplace_back(paramReg, param.defaultValue);
                        ++paramIndex;
                    }
                }
                gen.unnamedArgBase =
                    hasCollapse ? collapseBase : static_cast<u32>(node->constructor->parameters.size());

                // collapse 参数收拢（旧版 FuncDeclCollapseBase）：本帧实际实参 %base..
                // 收拢成 Array 落收拢参数寄存器；须在默认参数守卫前发射
                if(hasCollapse)
                    gen._chunk->emitRaw<CollapseArgs>(collapseReg, Integer{ collapseBase });

                // 默认值属于函数调用环境，不是生成器的虚拟全局层。
                gen.beginScope();
                for(const auto &[paramReg, exprNode] : defaultParams) {
                    // 仅当实参为 void(未传)时才以默认值覆盖
                    const Register voidFlag = gen.allocateRegister();
                    gen._chunk->emit<TestVoid>(paramReg, voidFlag);
                    gen._chunk->emit<Test>(voidFlag);
                    const size_t jmpIdx = gen._chunk->emit<NOP>();
                    Register defaultParamReg{ 0 };
                    if(!gen.expectValue(exprNode, defaultParamReg)) {
                        return;
                    }
                    gen._chunk->emit<DLocal>(defaultParamReg, paramReg);
                    const auto skipLabel = gen.makeLabel();
                    gen._chunk->repl<JmpNE>(jmpIdx, skipLabel);
                    gen.freeRegister(voidFlag);
                    gen.freeRegister(defaultParamReg);
                }
                gen.endScope();
            }


            if(node->constructor) {
                OptReg ignoreReg{};
                auto funChunk = gen.parseAst(node->constructor->body, ignoreReg);
                if(!funChunk) {
                    return; // 函数体生成失败(错误已记录在 _r),调用方以 nullptr 处理
                }

                // the last patch one ret
                if(auto &instVec = funChunk->getInstVec();
                   instVec.empty() || instVec.back()->opcode() != TacOpCode::Ret) {
                    gen.patchVoidRet(*funChunk);
                }

                auto *chunk = _rt.createCompilationObject<vm::Chunk>(std::move(*funChunk));
                const size_t paramCount = node->constructor->parameters.size();
                auto *initFuncMeta = _rt.createCompilationObject<FuncMeta>(static_cast<u32>(paramCount), chunk,
                                                                           std::move(gen._localVars));
                initFuncMeta->name = identifier;
                initFuncMeta->ownerClass = classMeta;
                classMeta->setConstructor(initFuncMeta);
            }
        }

        // finalize function placeholder
        if(Atom finalizeAtom = _rt.atomTable.intern("finalize"_str); classMeta->hasMember(finalizeAtom) < 0) {
            OptReg ignoreReg{};
            IRGenerator genFinalize{ _r, _rt, _sourceFile, _optimize };
            genFinalize.makeVirtualGlobalScope();
            auto voidReg = genFinalize.loadVoidReg();
            genFinalize._chunk->emit<Ret>(voidReg);
            auto funChunk = _rt.createCompilationObject<vm::Chunk>(*genFinalize.parseAst(nullptr, ignoreReg));
            auto *finalize = _rt.createCompilationObject<FuncMeta>(0, funChunk, Vec<LocalVariable>{});
            finalize->syntheticFinalizer = true;
            finalize->ownerClass = classMeta;
            classMeta->setMember(MemberShapeMeta{ .name = finalizeAtom, .isMethod = true }, ClassFieldMeta{ finalize });
        }
        endScope();
    }

    void IRGenerator::generate(const syntax::IdentifierExprNode *node, OptReg &optReg) {
        auto dst = allocateRegister();
        const auto identifier = getAtomFromToken(node->token);

        if(const auto variable = resolveLocalVariable(identifier)) {
            _chunk->emit<GLocal>(variable->reg, dst);
            optReg = dst;
            return;
        }

        if(isTopScope()) {
            loadGlobal(identifier, dst);
        } else {
            // dynamic get
            // but tjs2 doesn't support get up function scope local var
            // _chunk->emit<GUpval>(identifier, dst);
            // find on context
            _chunk->emit<GThis>(identifier, dst);
        }

        optReg = dst;
    }

    void IRGenerator::generate(const syntax::InternalIdentifierExprNode *node, OptReg &optReg) {
        auto dst = allocateRegister();

        switch(node->token.type()) {
            case syntax::TokenType::Global:
                _chunk->emit<Global>(dst);
                break;
            case syntax::TokenType::Super:
                _chunk->emit<Super>(dst);
                break;
            case syntax::TokenType::This:
                _chunk->emit<This>(dst);
                break;
            default:
                error("not support", node->location);
                return;
        }

        optReg = dst;
    }

    void IRGenerator::generate(const syntax::StmtDeclNode *node, OptReg &optReg) {
        return node->statement->generateBytecode(this, optReg);
    }

    void IRGenerator::emitFunctionHoisting(const syntax::BlockStmtNode *node) {
        if(!node)
            return;
        OptReg ignore{};
        for(const auto children : node->childrens) {
            if(const auto *fn = dynamic_cast<const syntax::FunctionDeclNode *>(children)) {
                fn->generateBytecode(this, ignore);
            }
        }
    }

    void IRGenerator::generate(const syntax::BlockStmtNode *node, OptReg &) {
        _chunk->addLine(node->location); // Rlc 行号（语句粒度）
        // block statement never return value
        beginScope();
        OptReg ignore{};
        // TJS 语义: 函数声明在块内任何代码执行前注册 (hoisting),
        // 允许先调用后声明的写法 (test_misc.tjs 第 1-2 行即此形态)
        emitFunctionHoisting(node);
        for(const auto children : node->childrens) {
            if(dynamic_cast<const syntax::FunctionDeclNode *>(children))
                continue; // 已提升, 避免重复注册
            children->generateBytecode(this, ignore);
        }
        endScope();
    }

    void IRGenerator::generate(const syntax::IfStmtNode *node, OptReg &) {
        _chunk->addLine(node->location); // Rlc 行号（语句粒度）
        OptReg ignore{};
        Register testReg{ 0 };
        if(!expectValue(node->test, testReg)) {
            return;
        }

        _chunk->emit<Test>(testReg);

        const size_t jmpNeIdx = _chunk->emit<NOP>();
        node->body->generateBytecode(this, ignore);
        size_t jmpIdx{};

        if(node->elseBody) {
            jmpIdx = _chunk->emit<NOP>();
        }

        _chunk->repl<JmpNE>(jmpNeIdx, makeLabel());

        if(node->elseBody) {
            node->elseBody->generateBytecode(this, ignore);
            // then 分支执行完应无条件跳过 else 分支；
            // 此处曾是 JmpNE（依赖陈旧的 ZF，导致真假两个分支都执行）
            _chunk->repl<Jmp>(jmpIdx, makeLabel());
        }

        freeRegister(testReg);
    }

    void IRGenerator::generate(const syntax::SwitchStmtNode *node, OptReg &) {
        _chunk->addLine(node->location); // Rlc 行号（语句粒度）
        using namespace vm;

        _breakStack.emplace_back();

        DEFER { _breakStack.pop_back(); };

        OptReg ignore{ 0 };

        Register testReg{ 0 };
        if(!expectValue(node->test, testReg)) {
            return;
        }

        size_t prevCaseJmpIdx{};
        const size_t matchLen = node->matches.size();
        for(size_t i = 0; i < matchLen; ++i) {
            auto &[matchExprVec, body] = node->matches[i];
            Vec<size_t> jmpEIdxVec{};
            for(const auto *matchExpr : matchExprVec) {
                Register matchReg{ 0 };

                if(!expectValue(matchExpr, matchReg))
                    return;

                Register dst = allocateRegister();
                _chunk->emit<EQ>(testReg, matchReg, dst);
                _chunk->emit<Test>(dst);
                freeRegister(dst);
                jmpEIdxVec.push_back(_chunk->emit<NOP>());
            }

            const size_t jmpIdx = _chunk->emit<NOP>();
            for(const size_t jmpEIdx : jmpEIdxVec) {
                _chunk->repl<JmpE>(jmpEIdx, makeLabel());
            }

            if(i != 0)
                _chunk->repl<Jmp>(prevCaseJmpIdx, makeLabel());

            body->generateBytecode(this, ignore);

            if(body != node->matches.back().second)
                prevCaseJmpIdx = _chunk->emit<NOP>();

            _chunk->repl<Jmp>(jmpIdx, makeLabel());
        }

        if(node->defaultBody)
            node->defaultBody->generateBytecode(this, ignore);

        const auto exitLabel = makeLabel();

        for(const size_t br : _breakStack.back()) {
            _chunk->repl<Jmp>(br, exitLabel);
        }
    }

    void IRGenerator::generate(const syntax::DoWhileStmtNode *node, OptReg &) {
        _chunk->addLine(node->location); // Rlc 行号（语句粒度）
        _breakStack.emplace_back();
        _continueStack.emplace_back();

        DEFER {
            _breakStack.pop_back();
            _continueStack.pop_back();
        };

        OptReg ignore{};
        const auto bodyLabel = makeLabel();

        node->body->generateBytecode(this, ignore);

        const auto testLabel = makeLabel();
        _continueStack.back().continueLabel = testLabel;
        for(const size_t idx : _continueStack.back().continues) {
            _chunk->repl<Jmp>(idx, testLabel);
        }

        Register testReg{ 0 };
        if(!expectValue(node->test, testReg)) {
            return;
        }

        _chunk->emit<Test>(testReg);
        const size_t jmpNEIdx = _chunk->emit<NOP>();
        _chunk->emit<Jmp>(bodyLabel);

        const auto exitLabel = makeLabel();
        _chunk->repl<JmpNE>(jmpNEIdx, exitLabel);
        for(const size_t idx : _breakStack.back()) {
            _chunk->repl<Jmp>(idx, exitLabel);
        }

        freeRegister(testReg);
    }

    void IRGenerator::generate(const syntax::ForStmtNode *node, OptReg &) {
        _chunk->addLine(node->location); // Rlc 行号（语句粒度）
        beginScope(); // TJS2 的 for 初始化子句拥有独立块作用域。
        _breakStack.emplace_back();
        _continueStack.emplace_back();

        DEFER {
            _breakStack.pop_back();
            _continueStack.pop_back();
            endScope();
        };
        OptReg ignore{};
        if(node->init)
            node->init->generateBytecode(this, ignore);

        const auto testLabel = makeLabel();

        size_t jmpNeIdx{};
        Register testReg{ 0 };
        if(node->test) {
            if(!expectValue(node->test, testReg))
                return;
            _chunk->emit<Test>(testReg);
            jmpNeIdx = _chunk->emit<NOP>();
        }

        node->body->generateBytecode(this, ignore);

        const auto stepLabel = makeLabel();
        _continueStack.back().continueLabel = stepLabel;
        for(const size_t idx : _continueStack.back().continues) {
            _chunk->repl<Jmp>(idx, stepLabel);
        }

        if(node->step) {
            Register stepReg{ 0 };
            if(!expectValue(node->step, stepReg)) {
                return;
            }
            freeRegister(stepReg);
        }

        _chunk->emit<Jmp>(testLabel);

        const auto exitLabel = makeLabel();
        if(node->test)
            _chunk->repl<JmpNE>(jmpNeIdx, exitLabel);
        for(const size_t idx : _breakStack.back()) {
            _chunk->repl<Jmp>(idx, exitLabel);
        }

        if(node->test)
            freeRegister(testReg);
    }

    void IRGenerator::generate(const syntax::WhileStmtNode *node, OptReg &) {
        _chunk->addLine(node->location); // Rlc 行号（语句粒度）
        _breakStack.emplace_back();
        _continueStack.emplace_back();

        DEFER {
            _breakStack.pop_back();
            _continueStack.pop_back();
        };

        OptReg ignore{};
        const auto loopLabel = makeLabel();

        Register testReg{ 0 };
        if(!expectValue(node->test, testReg)) {
            return;
        }

        _chunk->emit<Test>(testReg);
        const size_t jmpNeIdx = _chunk->emit<NOP>();

        node->body->generateBytecode(this, ignore);

        const auto testLabel = makeLabel();
        _continueStack.back().continueLabel = testLabel;
        for(const size_t idx : _continueStack.back().continues) {
            _chunk->repl<Jmp>(idx, testLabel);
        }

        _chunk->emit<Jmp>(loopLabel);
        const auto exitLabel = makeLabel();
        _chunk->repl<JmpNE>(jmpNeIdx, exitLabel);

        for(const size_t idx : _breakStack.back()) {
            _chunk->repl<Jmp>(idx, exitLabel);
        }

        freeRegister(testReg);
    }

    void IRGenerator::generate(const syntax::BreakStmtNode *node, OptReg &) {
        _chunk->addLine(node->location); // Rlc 行号（语句粒度）
        if(_breakStack.empty()) {
            error("break keyword must in loop or switch scope", node->location);
            return;
        }
        const size_t idx = _chunk->emit<NOP>();
        _breakStack.back().push_back(idx);
    }

    void IRGenerator::generate(const syntax::ContinueStmtNode *node, OptReg &) {
        _chunk->addLine(node->location); // Rlc 行号（语句粒度）
        if(_continueStack.empty()) {
            error("continue keyword must in loop or switch scope", node->location);
            return;
        }
        if(_continueStack.back().continueLabel.has_value()) {
            _chunk->emit<Jmp>(_continueStack.back().continueLabel.value());
        } else {
            const size_t idx = _chunk->emit<NOP>();
            _continueStack.back().continues.push_back(idx);
        }
    }

    void IRGenerator::generate(const syntax::TernaryExprNode *node, OptReg &optReg) {
        Register dst = allocateRegister();
        Register testReg{ 0 };
        if(!expectValue(node->test, testReg)) {
            return;
        }

        _chunk->emit<Test>(testReg);
        const size_t jmpNeIdx = _chunk->emit<NOP>();

        Register lhsReg{ 0 };
        if(!expectValue(node->lhsExpr, lhsReg)) {
            // 静默丢弃会让 `x = f() if cond` 形式的副作用凭空消失
            // （Initialize.tjs 的 global.kag 创建即属此类）。
            if(!_r.isFailed())
                error("ternary branch produced no value", node->lhsExpr->location);
            return;
        }

        _chunk->emit<DLocal>(lhsReg, dst);

        const size_t jmpIdx = _chunk->emit<NOP>();
        _chunk->repl<JmpNE>(jmpNeIdx, makeLabel());

        Register rhsReg{ 0 };
        if(!expectValue(node->rhsExpr, rhsReg)) {
            return;
        }

        _chunk->emit<DLocal>(rhsReg, dst);

        _chunk->repl<Jmp>(jmpIdx, makeLabel());
        freeRegister(testReg);
        optReg = dst;
    }

    void IRGenerator::generate(const syntax::IndexExprNode *node, OptReg &optReg) {
        Register objReg{ 0 };
        if(!expectValue(node->lhs, objReg))
            return;
        Register idxReg{ 0 };
        if(!expectValue(node->index, idxReg))
            return;
        Register dst = allocateRegister();
        _chunk->emit<GetIndex>(objReg, idxReg, dst);
        freeRegister(idxReg);
        freeRegister(objReg);
        optReg = dst;
    }

    Value IRGenerator::buildConstantContainer(const syntax::ExprNode *node) {
        if(const auto *array = dynamic_cast<const syntax::ArrayLiteralNode *>(node)) {
            auto *object = _rt.createCompilationObject<Array>(&_rt);
            for(const auto *element : array->elements)
                object->elements.push_back(buildConstantContainer(element));
            return Value{ static_cast<Object *>(object) };
        }
        if(const auto *dict = dynamic_cast<const syntax::DictLiteralNode *>(node)) {
            auto *object = _rt.createCompilationObject<Dictionary>();
            for(const auto &[key, element] : dict->pairs) {
                Value name = buildConstantContainer(key);
                if(name.toString().isFailed()) {
                    error("invalid constant dictionary key", key->location);
                    return {};
                }
                object->members[_rt.atomTable.intern(*name.asString().unwrap())] = buildConstantContainer(element);
            }
            return Value{ static_cast<Object *>(object) };
        }
        if(const auto *unary = dynamic_cast<const syntax::PrefixUnaryExprNode *>(node)) {
            Value value = buildConstantContainer(unary->rhs);
            const auto result =
                unary->token.type() == syntax::TokenType::Minus ? value.toSignChange() : value.toNumber();
            if(result.isFailed())
                error("invalid signed constant", node->location);
            return value;
        }
        const auto &token = node->token;
        if(token.type() == syntax::TokenType::Null)
            return Value{ static_cast<Object *>(nullptr) };
        switch(token.valueType()) {
            case syntax::TokenValueType::Integer:
                return Value{ token.getInteger() };
            case syntax::TokenValueType::Real:
                return Value{ token.getReal() };
            case syntax::TokenValueType::String:
                return Value{ token.getString() };
            case syntax::TokenValueType::Octet:
                return Value{ token.getOctet() };
            case syntax::TokenValueType::None:
                return {};
        }
        return {};
    }

    void IRGenerator::generate(const syntax::ArrayLiteralNode *node, OptReg &optReg) {
        if(node->isConstant) {
            const Value value = buildConstantContainer(node);
            if(_r.isFailed())
                return;
            const Register dst = allocateRegister();
            _chunk->emit<Load>(dst, _chunk->addConstant(Constant{ value.asObject().unwrap() }));
            optReg = dst;
            return;
        }
        Register dst = allocateRegister();
        _chunk->emit<NewArray>(dst, static_cast<Integer>(node->elements.size()));
        for(size_t i = 0; i < node->elements.size(); ++i) {
            auto *elm = node->elements[i];
            if(!elm)
                continue; // 空元素保持 void
            Register valReg{ 0 };
            if(!expectValue(elm, valReg))
                return;
            Register idxReg = allocateRegister();
            _chunk->emit<LoadImm>(idxReg, static_cast<Integer>(i));
            _chunk->emit<SetIndex>(dst, idxReg, valReg);
            freeRegister(idxReg);
            freeRegister(valReg);
        }
        optReg = dst;
    }

    void IRGenerator::generate(const syntax::DictLiteralNode *node, OptReg &optReg) {
        if(node->isConstant) {
            const Value value = buildConstantContainer(node);
            if(_r.isFailed())
                return;
            const Register dst = allocateRegister();
            _chunk->emit<Load>(dst, _chunk->addConstant(Constant{ value.asObject().unwrap() }));
            optReg = dst;
            return;
        }
        Register dst = allocateRegister();
        _chunk->emit<NewDict>(dst);
        for(const auto &[keyExpr, valueExpr] : node->pairs) {
            Register keyReg{ 0 };
            if(!expectValue(keyExpr, keyReg))
                return;
            Register valReg{ 0 };
            if(!expectValue(valueExpr, valReg))
                return;
            _chunk->emit<SetIndex>(dst, keyReg, valReg);
            freeRegister(keyReg);
            freeRegister(valReg);
        }
        optReg = dst;
    }

    void IRGenerator::generate(const syntax::RegexLiteralExprNode *node, OptReg &optReg) {
        Register dst = allocateRegister();
        // 模式文本按字符串字面量同路径入常量池（Atom 形态）
        _chunk->emit<NewRegExp>(dst, _chunk->addConstant(getAtomFromToken(node->token)));
        optReg = dst;
    }

    void IRGenerator::generate(const syntax::WithBaseExprNode *node, OptReg &optReg) {
        Register dst = allocateRegister();
        _chunk->emit<GetWith>(dst);
        optReg = dst;
    }

    void IRGenerator::generate(const syntax::WithStmtNode *node, OptReg &) {
        _chunk->addLine(node->location); // Rlc 行号（语句粒度）
        // with(obj) stmt：obj 求值一次压入 with 上下文栈，块结束弹出；
        // 异常穿越时随帧截断（freeCallFrame）
        Register objReg{ 0 };
        if(!expectValue(node->expr, objReg))
            return;
        _chunk->emit<WithPush>(objReg);
        freeRegister(objReg);

        OptReg ignore{};
        node->body->generateBytecode(this, ignore);

        _chunk->emit<WithPop>();
    }

    void IRGenerator::generate(const syntax::ReturnStmtNode *node, OptReg &) {
        _chunk->addLine(node->location); // Rlc 行号（语句粒度）
        if(node->expr) {
            Register reg{ 0 };
            if(!expectValue(node->expr, reg)) {
                return;
            }
            _chunk->emit<Ret>(reg);
            return;
        }
        _chunk->emit<Ret>(loadVoidReg());
    }

    void IRGenerator::generate(const syntax::DebuggerStmtNode *node, OptReg &) {
        _chunk->addLine(node->location); // Rlc 行号：调试器停机横幅与断点定位依赖该条目
        _chunk->emit<Debugger>();
    }

    LocalVariable *IRGenerator::resolveLocalVariable(const Atom identifier) {
        for(const auto index : std::ranges::reverse_view(_activeLocals)) {
            auto &var = _localVars[index];
            if(var.identifier == identifier) {
                return &var;
            }
        }
        return nullptr;
    }

    LocalVariable *IRGenerator::resolveCurrentLocalVariable(const Atom identifier) {
        for(size_t index = _activeLocals.size(); index > _scopeLocalStarts.back(); --index) {
            auto &variable = _localVars[_activeLocals[index - 1]];
            if(variable.identifier == identifier)
                return &variable;
        }
        return nullptr;
    }

    FuncMeta *IRGenerator::generateFuncMeta(const syntax::Parameters &parameters,
                                            const syntax::BlockStmtNode *body) const {
        auto gen = IRGenerator{ _r, _rt, _sourceFile, _optimize };
        gen.makeVirtualGlobalScope();

        // 调用约定：实参按位置落入帧寄存器 0..arity-1，参数寄存器必须连续分配，
        // 默认参数的守卫代码只能在全部参数分配完之后发射
        Vec<std::pair<Register, const syntax::ExprNode *>> defaultParams{};
        bool hasCollapse = false;
        u32 collapseBase = 0;
        Register collapseReg{ 0 };
        {
            u32 paramIndex = 0;
            for(const auto &param : parameters) {
                // 未命名 collapse（裸 `*`）名为空 Token：getString 解引用未初始化
                // 载荷会段错误，落一个不会被引用的占位名
                const auto varName = param.name.type() == syntax::TokenType::None ? _rt.atomTable.intern(String{})
                                                                                  : getAtomFromToken(param.name);
                const Register paramReg = gen.allocateRegister();
                if(param.collapse) {
                    // 收拢参数（`name*` / `*`，语法上必为最后一个）：
                    // 未命名基 = 其位次（= 前面具名参数个数）
                    hasCollapse = true;
                    collapseBase = paramIndex;
                    collapseReg = paramReg;
                }
                gen.addLocalVar(LocalVariable{ varName, paramReg, gen.makeLabel() });
                if(param.defaultValue)
                    defaultParams.emplace_back(paramReg, param.defaultValue);
                ++paramIndex;
            }
        }
        // `*` 展开实参转发本帧实际实参的起点（旧版 FuncDeclUnnamedArgArrayBase）
        gen.unnamedArgBase = hasCollapse ? collapseBase : static_cast<u32>(parameters.size());

        // collapse 参数收拢（旧版 FuncDeclCollapseBase）：本帧实际实参 %base..
        // 收拢成 Array 落收拢参数寄存器；须在默认参数守卫前发射
        if(hasCollapse)
            gen._chunk->emitRaw<CollapseArgs>(collapseReg, Integer{ collapseBase });

        // 函数体尚未打开 BlockStmt 作用域；默认值也必须在调用环境中
        // 用 GThis 查找成员，而不是虚拟全局层的 GGlobal。
        gen.beginScope();
        for(const auto &[paramReg, exprNode] : defaultParams) {
            // 默认参数语义（TJS2）：仅当对应实参为 void(未传)时才以默认值覆盖，
            // 否则实参已占据参数寄存器。降糖为 TestVoid + 条件跳过
            const Register voidFlag = gen.allocateRegister();
            gen._chunk->emit<TestVoid>(paramReg, voidFlag);
            gen._chunk->emit<Test>(voidFlag);
            const size_t jmpIdx = gen._chunk->emit<NOP>();
            Register defaultParamReg{ 0 };
            if(!gen.expectValue(exprNode, defaultParamReg)) {
                return nullptr;
            }
            gen._chunk->emit<DLocal>(defaultParamReg, paramReg);
            const auto skipLabel = gen.makeLabel();
            gen._chunk->repl<JmpNE>(jmpIdx, skipLabel);
            gen.freeRegister(voidFlag);
            gen.freeRegister(defaultParamReg);
        }
        gen.endScope();

        OptReg ignoreReg{};
        auto funChunk = gen.parseAst(body, ignoreReg);
        // 函数体含不支持语法(如前缀 &/*)时 parseAst 因 _r 失败而返回空 Opt;
        // 旧代码在此 assert——Debug 中止、Release 对空 Opt 解引用段错误。
        // 返回 nullptr 交给调用方走既有的优雅报错路径
        if(!funChunk) {
            return nullptr;
        }

        // the last instruction is not ret, patch one ret
        if(auto &instVec = funChunk->getInstVec(); instVec.empty() || instVec.back()->opcode() != TacOpCode::Ret) {
            gen.patchVoidRet(*funChunk);
        }

        auto *chunk = _rt.createCompilationObject<vm::Chunk>(std::move(*funChunk));
        auto *funcMeta = _rt.createCompilationObject<FuncMeta>(static_cast<u32>(parameters.size()), chunk,
                                                               std::move(gen._localVars));
        funcMeta->hasCollapse = hasCollapse;
        return funcMeta;
    }

    Register IRGenerator::loadVoidReg() {
        if(!_empty.has_value()) {
            _empty = allocateRegister();
            _chunk->emit<Load>(_empty.value(), ConstIdx{ 0 });
        }
        return _empty.value();
    }

    void IRGenerator::patchVoidRet(vm::Chunk &funChunk) {
        // 给 parseAst 返回的 chunk 补"返回 void"的 ret。不能复用 loadVoidReg()：
        // parseAst 返回后 _chunk 已替换为丢弃用暂存 chunk，其 Load 会发射错位，
        // Ret 读到寄存器池陈旧值（无 return 函数/构造器曾泄漏池内旧对象）。
        // 体生成期已装载的 _empty 寄存器可直接复用。
        const Register voidReg = _empty.has_value() ? *_empty : [&] {
            const Register reg = allocateRegister();
            funChunk.emit<Load>(reg, ConstIdx{ 0 });
            return reg;
        }();
        funChunk.emit<Ret>(voidReg);
        funChunk.setRegCount(_regNextIndex);
    }

    Atom IRGenerator::getAtomFromToken(const syntax::Token &token) const {
        return _rt.atomTable.intern(token.getString());
    }

    void IRGenerator::genTokenValueLoadInst(Register reg, const syntax::Token &token) const {
        if(token.type() == syntax::TokenType::Null) {
            _chunk->emit<Load>(reg, _chunk->addConstant(Constant{ static_cast<Object *>(nullptr) }));
            return;
        }
        switch(token.valueType()) {
            case syntax::TokenValueType::Real:
                _chunk->emit<Load>(reg, _chunk->addConstant(token.getReal()));
                break;
            case syntax::TokenValueType::String:
                _chunk->emit<Load>(reg, _chunk->addConstant(getAtomFromToken(token)));
                break;
            case syntax::TokenValueType::Octet: {
                // octet 字面量走常量池(payload 所有权随 Constant)
                auto *payload = SharedPayload<Octet>::makeSingle(Octet{ token.getOctet() });
                _chunk->emit<Load>(reg, _chunk->addConstant(Constant{ payload }));
                break;
            }
            case syntax::TokenValueType::Integer:
                _chunk->emit<LoadImm>(reg, token.getInteger());
                break;
            case syntax::TokenValueType::None:
                // void 值（void 字面量 / 缺省 else 分支）：常量池 0 号约定为 Void。
                // 旧实现什么都不发射，目标寄存器保留陈旧值——`x === void` 等比较
                // 因此读到垃圾而非 void
                _chunk->emit<Load>(reg, ConstIdx{ 0 });
                break;
        }
    }
} // namespace cial::inter
