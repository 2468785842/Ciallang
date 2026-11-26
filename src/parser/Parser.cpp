/*
 * Copyright (c) 2024/5/6 下午8:16
 *
 * /\  _` \   __          /\_ \  /\_ \
 * \ \ \/\_\ /\_\     __  \//\ \ \//\ \      __      ___      __
 *  \ \ \/_/_\/\ \  /'__`\  \ \ \  \ \ \   /'__`\  /' _ `\  /'_ `\
 *   \ \ \L\ \\ \ \/\ \L\.\_ \_\ \_ \_\ \_/\ \L\.\_/\ \/\ \/\ \L\ \
 *    \ \____/ \ \_\ \__/.\_\/\____\/\____\ \__/.\_\ \_\ \_\ \____ \
 *     \/___/   \/_/\/__/\/_/\/____/\/____/\/__/\/_/\/_/\/_/\/___L\ \
 *                                                            /\____/
 *                                                            \_/__/
 *
 */

#include "Parser.hpp"

#include <fmt/core.h>

#include "parser/ast/DeclNode.hpp"
#include "parser/ast/ExprNode.hpp"
#include "parser/ast/StmtNode.hpp"

namespace cial::syntax {
    using namespace Common;

    static ExprNode *createExpressionNode(Result &r, Parser *parser) {
        // expect "("
        if(!parser->expect(r, TokenType::LParenthesis))
            return nullptr;

        const auto node = parser->parseExpression(r, true);

        // expect ")"
        if(!parser->expect(r, TokenType::RParenthesis))
            return nullptr;
        return node;
    }

    /**
     * NOTE: This language allows commas to represent implicit 'void' arguments.
     * e.g.
     * a(,) -> a(void, void)
     * a(,,) -> a(void, void, void)
     * a(2,) -> a(2, void)
     * a(,2) -> a(void, 2)
     */
    // 实参扫描：arg 表达式的 depth-0 末尾若是 `*`（其后紧随 `,`/`)`），
    // 该实参是展开实参 `expr*`—— Pratt 表达式会把顶层 `*` 吃成乘法，
    // 需先探测再以 product 优先级上限解析（乘法不进前缀循环，`*` 留给调用方消费）
    static bool argEndsWithTopLevelAsterisk(Result &r, Parser *parser) {
        // 实参扫描：arg 的 depth-0 末尾 token 是否 `*`（紧随 `,`/`)`）——
        // `expr*` 展开实参标记。Pratt 会把顶层 `*` 吃成乘法，须先探测再以
        // product 优先级上限解析（乘法不进中缀循环，`*` 留给调用方消费）
        int depth = 0;
        TokenType prev = TokenType::Invalid;
        for(size_t k = 1;; ++k) {
            if(!parser->lookAhead(r, k))
                return false;
            Token *token{};
            if(!parser->peekTokenAt(r, token, k))
                return false;
            switch(token->type()) {
                case TokenType::LParenthesis:
                case TokenType::LBracket:
                case TokenType::LeftCurlyBrace:
                    ++depth;
                    prev = token->type();
                    break;
                case TokenType::RParenthesis:
                case TokenType::RBracket:
                case TokenType::RightCurlyBrace:
                    if(depth == 0)
                        return prev == TokenType::Asterisk && k >= 2;
                    --depth;
                    prev = token->type();
                    break;
                case TokenType::Comma:
                    if(depth == 0)
                        return prev == TokenType::Asterisk && k >= 2;
                    prev = token->type();
                    break;
                default:
                    prev = token->type();
                    break;
            }
            if(depth < 0)
                return false;
        }
    }

    static bool parseArguments(Result &r, Parser *parser, ProcCallExprNode *node) {
        bool expectArgument = true;

        while(!parser->peek(r, TokenType::RParenthesis)) {
            if(expectArgument) {
                // 检查当前token是否为逗号
                if(parser->peek(r, TokenType::Comma)) {
                    // 遇到逗号，添加隐式void参数
                    node->arguments.push_back(parser->astBuilder()->makeNode<ValueExprNode>(Token{}));

                    // 期望并消耗逗号
                    if(!parser->expect(r, TokenType::Comma))
                        return false;
                    // 继续期望参数
                    expectArgument = true;
                } else if(parser->peek(r, TokenType::Omit)) {
                    // `...`：省略透传（tjs.y T_OMIT → AddOmitArg）
                    Token omitToken{};
                    parser->consume(r, omitToken);
                    node->arguments.push_back(parser->astBuilder()->makeNode<OmitArgExprNode>(omitToken));
                    expectArgument = false;
                } else if(parser->peek(r, TokenType::Asterisk) &&
                          (parser->peekAt(r, 2, TokenType::Comma) || parser->peekAt(r, 2, TokenType::RParenthesis))) {
                    // 裸 `*`：未命名展开（旧版 fatUnnamedExpand）
                    Token starToken{};
                    parser->consume(r, starToken);
                    node->arguments.push_back(parser->astBuilder()->makeNode<ExpandArgExprNode>(starToken, nullptr));
                    expectArgument = false;
                } else {
                    const bool expand = argEndsWithTopLevelAsterisk(r, parser);
                    const auto pre = expand ? Precedence::product : Precedence::lowest;

                    // 解析表达式参数
                    auto *expr = parser->parseExpression(r, false, pre);
                    if(!expr)
                        return false;
                    if(expand) {
                        // 消费展开标记 `*`（product 上限解析下未被中缀循环吞掉）
                        Token starToken{};
                        if(!parser->expect(r, TokenType::Asterisk))
                            return false;
                        node->arguments.push_back(parser->astBuilder()->makeNode<ExpandArgExprNode>(starToken, expr));
                    } else {
                        node->arguments.push_back(expr);
                    }
                    expectArgument = false;
                }
            } else {
                // 期望逗号
                if(!parser->expect(r, TokenType::Comma))
                    return false;
                expectArgument = true;
            }
        }

        // 处理尾随逗号后的隐式void参数
        // 只有在expectArgument为true时才添加void参数
        if(expectArgument) {
            node->arguments.push_back(parser->astBuilder()->makeNode<ValueExprNode>(Token{}));
        }

        return true;
    }

    // tjs.y:339 variable_type：`":" symbol|void|int|real|string|/octet`，原作者注释
    // "It is not currently effect. Ignore types."——仅接受并丢弃，不进 AST
    static void parseTypeAnnotation(Result &r, Parser *parser, const Token &name) {
        if(!parser->peek(r, TokenType::Colon))
            return;
        parser->consume(r);

        Token type{};
        if(!parser->consume(r, type) ||
           (type.type() != TokenType::Identifier && type.type() != TokenType::Void && type.type() != TokenType::Int &&
            type.type() != TokenType::Real && type.type() != TokenType::String && type.type() != TokenType::Octet)) {
            parser->error(r, "type annotation expect symbol or void/int/real/string/octet", name);
        }
    }

    static bool parseParameters(Result &r, Parser *parser, Parameters &parameters, const Token &name) {
        if(!parser->expect(r, TokenType::LParenthesis))
            return false;

        if(parser->peek(r, TokenType::RParenthesis)) {
            parser->consume(r);
            return true;
        }

        for(;;) {
            // 裸 `*`：未命名收拢参数（tjs.y func_decl_arg_collapse，必须是最后一个）
            if(parser->peek(r, TokenType::Asterisk)) {
                Token starToken{};
                parser->consume(r, starToken);
                parameters.push_back(FuncParam{ Token{}, nullptr, true });
                if(!parser->expect(r, TokenType::RParenthesis))
                    return false;
                break;
            }

            if(!parser->peek(r, TokenType::Identifier)) {
                parser->error(r, "function parameter expect a identifier", name);
                return false;
            }
            Token identifier{};
            parser->consume(r, identifier);

            // `a : type`（tjs.y func_decl_arg：variable_type 在默认值/收拢 `*` 之前）
            parseTypeAnnotation(r, parser, identifier);

            // default value
            ExprNode *expr = nullptr;
            if(parser->peek(r, TokenType::Assignment)) {
                parser->consume(r);
                Token *assignmentToken{};
                parser->current(r, assignmentToken);
                expr = parser->parseExpression(r, false);
                if(!expr)
                    return false;
            }

            // `name*`：命名收拢参数（必须是最后一个，tjs.y 同款不支持默认值）
            if(parser->peek(r, TokenType::Asterisk)) {
                parser->consume(r);
                parameters.push_back(FuncParam{ std::move(identifier), nullptr, true });
                if(!parser->expect(r, TokenType::RParenthesis))
                    return false;
                break;
            }

            parameters.push_back(FuncParam{ std::move(identifier), expr, false });

            if(parser->peek(r, TokenType::RParenthesis)) {
                parser->consume(r);
                break;
            }

            if(!parser->expect(r, TokenType::Comma))
                return false;
        }

        return true;
    }

    bool Parser::lookAhead(Result &r, const size_t count) {
        while(count > _lexer.tokenSize() && _lexer.hasNext()) {
            Token *token{ nullptr };
            if(!_lexer.next(token))
                break;

            if(token->type() == TokenType::LineComment || token->type() == TokenType::BlockComment) {
                // 深前视时队首是尚未消费的实参；注释是 next() 刚追加的队尾。
                _lexer.discardLastToken();
            }
        }
        // 须能供给 count 个才算成功：EOF 时 buffer 不足 count（旧判据 != 0
        // 会虚报成功，深前视的调用方 peekTokenAt(count) 越界读出垃圾 token）
        return _lexer.tokenSize() >= count;
    }

    bool Parser::peek(Result &r, const TokenType tokenType) {
        if(!lookAhead(r, 1))
            return false;
        Token *token;
        _lexer.peekToken(token);
        return token->type() == tokenType;
    }

    bool Parser::peekAt(Result &r, const size_t count, const TokenType tokenType) {
        if(!lookAhead(r, count))
            return false;
        Token *token;
        _lexer.peekTokenAt(token, count);
        return token->type() == tokenType;
    }

    bool Parser::consume(Result &r) {
        Token token{};
        return consume(r, token);
    }

    bool Parser::consume(Result &r, Token &token) {
        if(!lookAhead(r, 1)) {
            return false;
        }

        return _lexer.takeOverToken(token);
    }

    bool Parser::current(Result &r, Token *&token) {
        if(!lookAhead(r, 1))
            return false;

        _lexer.peekToken(token);

        return true;
    }

    bool Parser::expect(Result &r, const TokenType tokenType) {
        std::string expectedName = tokenTypeToStr(tokenType);
        Token tToken{};

        if(!lookAhead(r, 1)) {
            // 词法耗尽：无缓冲 token，用 EOF 插入点定位；已有首条诊断时不补报
            if(!r.isFailed())
                _sourceFile.error(r, fmt::format("expected token '{}' but reached end of file", expectedName),
                                  _sourceFile.eofSpan(), "parse.expected-token");
            return false;
        }

        // takeOverToken 在 EOF 时返回 false，但 tToken 已携带 EOF token 的范围
        if(!_lexer.takeOverToken(tToken)) {
            if(!r.isFailed())
                error(r, fmt::format("expected token '{}' but reached end of file", expectedName), tToken,
                      "parse.expected-token");
            return false;
        }

        if(tToken.type() != tokenType) {
            // Identifier 的类型名不能定位问题：显示实际词素
            std::string actualName = tToken.name();
            if(tToken.type() == TokenType::Identifier)
                actualName = tToken.getString().toStdStr();
            std::string str{ fmt::format("expected token '{}' but found '{}'.", expectedName, actualName) };
            std::string code{ "parse.expected-token" };
            if(tToken.type() == TokenType::Error) {
                // 词法错误由 Parser 单一上报：透传消息与稳定码，不重复包装
                str = tToken.getString().toStdStr();
                code = tToken.code.empty() ? "lex.error" : tToken.code;
            }
            error(r, str, tToken, code);
            return false;
        }

        return true;
    }

    /**
     * 获取下一个Token优先级
     * @return Token优先级
     */
    Precedence Parser::nextInfixPrecedence(Result &r, const bool enableCommaExpr) {
        if(lookAhead(r, 1)) {
            Token *token;
            _lexer.peekToken(token);
            if(const auto infixParser = infixParserFor(token->type(), enableCommaExpr))
                return infixParser->precedence();
        }
        return Precedence::lowest;
    }

    void Parser::synchronize(Result &r) {
        while(lookAhead(r, 1)) {
            Token *token{};
            if(!current(r, token))
                return;

            switch(token->type()) {
                case TokenType::Function:
                case TokenType::Class:
                case TokenType::Var:
                case TokenType::Const:
                case TokenType::For:
                case TokenType::If:
                case TokenType::While:
                case TokenType::Return:
                    return;
                default:
                    if(!consume(r))
                        return;
            }
        }
    }

    AstNode *Parser::parse(Result &r) {
        auto *global = _astBuilder.makeNode<BlockStmtNode>();
        if(!parseScope(r, global) && !r.isFailed())
            r.error("incomplete or invalid declaration", {}, {}, "parse.incomplete");
        return global;
    }

    bool Parser::parseScope(Result &r, BlockStmtNode *blockStmtNode, const TokenType terminatorToken) {
        bool success = true;
        // 门控用缓冲计数而非 _lexer.hasNext()：深前视（如调用实参的 `*` 展开扫描）
        // 会提前把源读到 EOF 翻转 hasNext，若以此退出循环，块体将整体不解析
        while(_lexer.tokenSize() > 0 || _lexer.hasNext()) {
            if(!lookAhead(r, 1))
                break;
            if(peek(r, terminatorToken))
                break;
            auto *statement = parseDeclaration(r);

            // error sync
            if(!statement) {
                success = false;
                consume(r);
                synchronize(r);
                continue;
            }

            blockStmtNode->childrens.push_back(statement);
        }

        // 因 EOF 退出且未见到终结符：在此报告缺失项与 EOF 插入点，
        // 不再让顶层以 "incomplete or invalid declaration" 泛化兜底
        if(terminatorToken != TokenType::EndOfFile && !r.isFailed() && !peek(r, terminatorToken)) {
            expect(r, terminatorToken);
        }
        return success;
    }

    DeclNode *Parser::parseDeclaration(Result &r) {
        Token *token{};
        if(!current(r, token))
            return nullptr;

        if(const auto *declParser = declParserFor(token->type())) {
            Token t{};
            consume(r, t);
            return declParser->parse(r, this, &t);
        }

        if(const auto *stmt = parseStatement(r, true)) {
            return _astBuilder.makeNode<StmtDeclNode>(stmt);
        }

        return nullptr;
    }

    ExprNode *Parser::parseExpression(Result &r, const bool enableCommaExpr, const Precedence pre) {
        Token token{};
        if(!consume(r, token))
            return nullptr;

        // 前缀
        const auto *prefixParser = prefixParserFor(token.type());

        if(!prefixParser) {
            // 词法 Error token 的消息在此透传，不丢弃原始错误信息
            if(token.type() == TokenType::Error) {
                error(r, token.getString().toStdStr(), token, token.code.empty() ? "lex.error" : token.code);
                return nullptr;
            }
            error(r, fmt::format("unable prefix parse for token '{}'.", token.name()), token,
                  "parse.invalid-expression");
            return nullptr;
        }

        ExprNode *lhs = prefixParser->parse(r, this, &token);
        if(!lhs) {
            // 子解析器已给出首条诊断时不再补报，避免级联
            if(!r.isFailed())
                error(r, "unexpected empty ast node.", token, "parse.invalid-expression");
            return nullptr;
        }

        // 中缀
        while(pre < nextInfixPrecedence(r, enableCommaExpr)) {
            if(!consume(r, token))
                break;

            const auto infixParser = infixParserFor(token.type(), enableCommaExpr);
            if(infixParser == nullptr) {
                error(r, fmt::format("unable infix parse for token '{}' not found parser.", token.name()), token,
                      "parse.invalid-expression");
                break;
            }

            lhs = infixParser->parse(r, this, lhs, &token);

            if(lhs == nullptr)
                break;
        }

        // 后缀 if(`expr if cond`,tjs.y expr 层级):绑定比逗号更松,
        // Pratt 主循环的 lowest 门槛(while pre < prec)在顶层入口拦不住它,
        // 在此统一绑定。仅 lowest 入口生效:嵌套调用(优先级 > lowest)不得消费 if,
        // 否则 `x = a if b` 的 lhs 会退化为 a 而非整个赋值
        if(pre == Precedence::lowest && peek(r, TokenType::If)) {
            Token ifToken{};
            if(consume(r, ifToken)) {
                lhs = S_SuffixIfInfixParser.parse(r, this, lhs, &ifToken);
            }
        }
        return lhs;
    }

    /**
     * 解析代码块中的语句
     * if(a > b){
     *      var a = 1; <- parseStatement
     *      ...more    <- parseStatement
     *      var b = a; <- parseStatement
     * }
     */
    StmtNode *Parser::parseStatement(Result &r, const bool enableCommaExpr) {
        Token *token{};

        // just peek
        if(!current(r, token))
            return nullptr;

        if(const auto stmtParser = stmtParserFor(token->type())) {
            Token t{};
            consume(r, t);
            return stmtParser->parse(r, this, &t);
        }

        // maybe ExpressionStatement

        if(const auto *expr = parseExpression(r, enableCommaExpr)) {
            auto *statementNode = _astBuilder.makeNode<ExprStmtNode>(expr);
            statementNode->location = expr->location;

            // ;
            if(expect(r, TokenType::SemiColon))
                return statementNode;
        }

        return nullptr;
    }

    const DeclParser *Parser::declParserFor(const TokenType type) {
        const auto it = S_DeclParsers.find(type);
        return it != S_DeclParsers.end() ? it->second : nullptr;
    }

    const StmtParser *Parser::stmtParserFor(const TokenType type) {
        const auto it = S_StmtParsers.find(type);
        return it != S_StmtParsers.end() ? it->second : nullptr;
    }

    /**
     * 尝试获取一个前缀表达式Token的解析器
     *
     * @param type has TokenParser -> TokenParser
     *             else -> nullptr
     * @return Token解析器
     */
    const PrefixParser *Parser::prefixParserFor(const TokenType type) {
        const auto it = S_PrefixParsers.find(type);
        return it != S_PrefixParsers.end() ? it->second : nullptr;
    }

    /**
     * 尝试获取一个中缀表达式Token的解析器
     *
     * @return Token解析器
     */
    const InfixParser *Parser::infixParserFor(const TokenType type, const bool enableCommaExpr) {
        if(!enableCommaExpr && type == TokenType::Comma)
            return nullptr;
        const auto it = S_InfixParsers.find(type);
        return it != S_InfixParsers.end() ? it->second : nullptr;
    }

    /////////////////////////////////////////////////////////////////

    DeclNode *PropertyDeclParser::parse(Result &r, Parser *parser, Token *token) const {
        if(!parser->peek(r, TokenType::Identifier)) {
            parser->error(r, "property name must be identifier", *token);
            return nullptr;
        }
        Token identifier{};
        if(!parser->consume(r, identifier))
            return nullptr;

        auto *propertyDeclNode = parser->astBuilder()->makeNode<PropertyDeclNode>(identifier);

        if(!parser->peek(r, TokenType::LeftCurlyBrace)) {
            parser->error(r, "property expect {", *token);
            return nullptr;
        }
        parser->consume(r);

        FunctionDeclNode *setter{ nullptr };
        FunctionDeclNode *getter{ nullptr };

        while(!parser->peek(r, TokenType::RightCurlyBrace)) {
            if(parser->peek(r, TokenType::Setter)) {
                if(setter) {
                    parser->error(r, "setter already defined", *setter);
                    return nullptr;
                }

                Token setterToken;
                parser->consume(r, setterToken);

                Parameters params;
                if(!parseParameters(r, parser, params, setterToken)) {
                    return nullptr;
                }

                if(params.empty()) {
                    parser->error(r, "setter params too few", setterToken);
                    return nullptr;
                }

                if(params.size() > 1) {
                    parser->error(r, "setter params too many", setterToken);
                    return nullptr;
                }

                if(!parser->peek(r, TokenType::LeftCurlyBrace)) {
                    parser->error(r, "setter expect token '{'", setterToken);
                    return nullptr;
                }
                parser->consume(r);

                setter = parser->astBuilder()->makeNode<FunctionDeclNode>(setterToken);
                setter->parameters = std::move(params);
                setter->body = parser->astBuilder()->makeNode<BlockStmtNode>();

                if(!parser->parseScope(r, setter->body, TokenType::RightCurlyBrace)) {
                    return nullptr;
                }

                if(!parser->peek(r, TokenType::RightCurlyBrace)) {
                    parser->error(r, "setter expected token '}'", *token);
                    return nullptr;
                }
                parser->consume(r);
                continue;
            }

            if(parser->peek(r, TokenType::Getter)) {
                if(getter) {
                    parser->error(r, "getter already defined", getter->location);
                    return nullptr;
                }
                Token getterToken;
                parser->consume(r, getterToken);

                if(parser->peek(r, TokenType::LParenthesis)) {
                    parser->consume(r);
                    if(!parser->expect(r, TokenType::RParenthesis))
                        return nullptr;
                }

                // `getter() : type` / `getter : type`（tjs.y:450 variable_type）
                parseTypeAnnotation(r, parser, getterToken);

                if(!parser->peek(r, TokenType::LeftCurlyBrace)) {
                    parser->error(r, "getter expect token '{'", getterToken);
                    return nullptr;
                }

                parser->consume(r);

                getter = parser->astBuilder()->makeNode<FunctionDeclNode>(getterToken);
                getter->body = parser->astBuilder()->makeNode<BlockStmtNode>();

                if(!parser->parseScope(r, getter->body, TokenType::RightCurlyBrace)) {
                    return nullptr;
                }

                if(!parser->peek(r, TokenType::RightCurlyBrace)) {
                    parser->error(r, "getter expected token '}'", *token);
                    return nullptr;
                }
                parser->consume(r);

                continue;
            }

            Token *t{};
            parser->current(r, t);
            parser->error(r, "expect getter or setter", t ? *t : *token);
            return nullptr;
        }

        Token end;
        if(!parser->consume(r, end) || end != TokenType::RightCurlyBrace) {
            parser->error(r, "property expect }", *token);
            return nullptr;
        }

        propertyDeclNode->setter = setter;
        propertyDeclNode->getter = getter;
        propertyDeclNode->location.start(token->location.start());
        propertyDeclNode->location.end(end.location.end());

        return propertyDeclNode;
    }

    DeclNode *VarDeclParser::parse(Result &r, Parser *parser, Token *token) const {
        VarDeclNode *varDeclNode{ nullptr };
        if(!parser->peek(r, TokenType::Identifier)) {
            // 声明缺名字：指向实际 token，错误同步后其余声明仍可被发现
            Token *bad{};
            if(parser->current(r, bad))
                parser->error(r, "declaration expects an identifier", *bad, "parse.expected-token");
            return nullptr;
        }

        Token identifier;
        parser->consume(r, identifier);
        const auto line = identifier.location;

        // `var a : type`（tjs.y variable_id：variable_type，文档性忽略）
        parseTypeAnnotation(r, parser, identifier);

        // const 必须初始化（对齐原版编译期行为：const E; 报错；赋值/自增等
        // 只读性原版不强制——实测全局/局部/for 递增全部放行）
        if(token->type() == TokenType::Const && !parser->peek(r, TokenType::Assignment)) {
            parser->error(r, "const declaration must be initialized", identifier);
            return nullptr;
        }

        if(parser->peek(r, TokenType::SemiColon)) {
            parser->consume(r);
            varDeclNode = parser->astBuilder()->makeNode<VarDeclNode>(identifier, nullptr, nullptr);
            varDeclNode->location = line;
            return varDeclNode;
        }

        ExprNode *rhs{};
        if(parser->peek(r, TokenType::Assignment)) {
            parser->consume(r);
            rhs = parser->parseExpression(r, false);

            if(!rhs)
                return nullptr;
        }

        VarDeclNode *varDecl{};
        if(parser->peek(r, TokenType::Comma)) {
            parser->consume(r);
            varDecl = dynamic_cast<VarDeclNode *>(parse(r, parser, token));
            if(!varDecl)
                return nullptr;
        }

        if(!varDecl && !parser->expect(r, TokenType::SemiColon)) {
            return nullptr;
        }

        varDeclNode = parser->astBuilder()->makeNode<VarDeclNode>(identifier, rhs, varDecl);
        varDeclNode->location = line;
        if(rhs)
            varDeclNode->location.end(rhs->location.end());

        return varDeclNode;
    }

    DeclNode *FunctionDeclParser::parse(Result &r, Parser *parser, Token *token) const {
        if(!parser->peek(r, TokenType::Identifier)) {
            parser->error(r, "function name must be identifier", *token);
            return nullptr;
        }
        Token identifier{};
        if(!parser->consume(r, identifier))
            return nullptr;

        auto *functionDeclNode = parser->astBuilder()->makeNode<FunctionDeclNode>(identifier);

        // it's ok
        // function a {
        // }
        if(parser->peek(r, TokenType::LParenthesis)) {
            if(!parseParameters(r, parser, functionDeclNode->parameters, *token)) {
                return nullptr;
            }
        }

        // 返回值类型注解（tjs.y func_def：func_decl_arg_opt variable_type block）
        parseTypeAnnotation(r, parser, *token);

        if(!parser->peek(r, TokenType::LeftCurlyBrace)) {
            parser->error(r, "function expect {", *token);
            return nullptr;
        }

        auto *body = dynamic_cast<BlockStmtNode *>(parser->parseStatement(r, true));

        if(!body)
            return nullptr;

        functionDeclNode->body = body;
        functionDeclNode->location = body->location;

        return functionDeclNode;
    }

    DeclNode *ClassDeclParser::parse(Result &r, Parser *parser, Token *token) const {
        if(!parser->peek(r, TokenType::Identifier)) {
            parser->error(r, "class name must be identifier", *token);
            return nullptr;
        }
        Token identifier{};
        if(!parser->consume(r, identifier))
            return nullptr;

        auto *classDeclNode = parser->astBuilder()->makeNode<ClassDeclNode>(identifier);

        Vec<IdentifierExprNode *> extends{};
        if(parser->peek(r, TokenType::Extends)) {
            do {
                parser->consume(r);
                // tjs.y:464-477 的 class_extender 接受 expr_no_comma。基类最终仍按
                // 名字在全局查找（ClassMeta::extends 为 Atom 列表），因此允许
                // `global.Name` 与 `Name` 两种写法：取表达式最右侧的成员名，
                // 与 TJS2 在该位置按全局名解析的结果一致。
                auto *expr = parser->parseExpression(r, false);
                if(!expr) {
                    parser->error(r, "class extends must be an expression", identifier);
                    return nullptr;
                }
                const auto *identifierExpr = dynamic_cast<const IdentifierExprNode *>(expr);
                if(!identifierExpr) {
                    if(const auto *dot = dynamic_cast<const BinaryExprNode *>(expr);
                       dot && dot->token.type() == TokenType::Dot) {
                        identifierExpr = dynamic_cast<const IdentifierExprNode *>(dot->rhs);
                    }
                }
                if(!identifierExpr) {
                    parser->error(r, "class extends must name a base class", identifier);
                    return nullptr;
                }
                extends.push_back(const_cast<IdentifierExprNode *>(identifierExpr));
            } while(parser->peek(r, TokenType::Comma));

            classDeclNode->extends = std::move(extends);
        }

        if(!parser->peek(r, TokenType::LeftCurlyBrace)) {
            parser->error(r, "class expect {", *token);
            return nullptr;
        }

        parser->consume(r);

        FunctionDeclNode *constructor{};
        Vec<const VarDeclNode *> varDeclVec{};
        Vec<FunctionDeclNode *> funcDeclVec{};
        Vec<PropertyDeclNode *> propertyDeclVec{};

        while(!parser->peek(r, TokenType::RightCurlyBrace)) {
            auto *stmt = parser->parseDeclaration(r);
            if(!stmt)
                return nullptr;

            if(auto *varDecl = dynamic_cast<VarDeclNode *>(stmt)) {
                // `var a, b;` 是单节点 + next 逗号链：逐个登记，链上后续名字
                // 与首个名字同等注册（此前只收头节点，实例化缺后续成员）
                for(const VarDeclNode *node = varDecl; node; node = node->next)
                    varDeclVec.push_back(node);
                continue;
            }

            if(auto *propertyDecl = dynamic_cast<PropertyDeclNode *>(stmt)) {
                propertyDeclVec.push_back(propertyDecl);
                continue;
            }

            if(auto *funcDecl = dynamic_cast<FunctionDeclNode *>(stmt)) {
                if(funcDecl->token.getString() == identifier.getString()) {
                    if(constructor) {
                        parser->error(r, "class already have constructor function", *funcDecl);
                        return nullptr;
                    }
                    constructor = funcDecl;
                } else {
                    funcDeclVec.push_back(funcDecl);
                }
                continue;
            }

            if(auto *nested = dynamic_cast<ClassDeclNode *>(stmt)) {
                // tjs.y:456 class_def -> block -> ... -> statement -> class_def
                classDeclNode->nestedClasses.push_back(nested);
                continue;
            }

            if(auto *statement = dynamic_cast<StmtDeclNode *>(stmt)) {
                classDeclNode->statements.push_back(statement->statement);
                continue;
            }

            parser->error(r, "unsupported class declaration", *stmt);
            return nullptr;
        }

        Token end;
        if(parser->peek(r, TokenType::RightCurlyBrace)) {
            parser->consume(r, end);
        } else {
            parser->error(r, "class expect }", *token);
            return nullptr;
        }

        classDeclNode->constructor = constructor;
        classDeclNode->propertyDeclVec = std::move(propertyDeclVec);
        classDeclNode->varDeclVec = std::move(varDeclVec);
        classDeclNode->funcDeclVec = std::move(funcDeclVec);

        classDeclNode->location.start(token->location.start());
        classDeclNode->location.end(end.location.end());

        return classDeclNode;
    }


    StmtNode *BlockStmtParser::parse(Result &r, Parser *parser, Token *token) const {
        auto *scope = parser->astBuilder()->makeNode<BlockStmtNode>();

        scope->location.start(token->location.start());

        if(!parser->parseScope(r, scope, TokenType::RightCurlyBrace)) {
            return nullptr;
        }

        if(!parser->peek(r, TokenType::RightCurlyBrace)) {
            if(!r.isFailed())
                parser->error(r, "scope expected token '}'", *token);

            return nullptr;
        }

        Token terminatorToken{};
        parser->consume(r, terminatorToken);

        scope->location.end(terminatorToken.location.end());
        return scope;
    }

    StmtNode *TryStmtParser::parse(Result &r, Parser *parser, Token *token) const {
        auto *tryBlock = parser->astBuilder()->makeNode<BlockStmtNode>();

        if(!parser->expect(r, TokenType::LeftCurlyBrace)) {
            return nullptr;
        }

        if(!parser->parseScope(r, tryBlock, TokenType::RightCurlyBrace)) {
            return nullptr;
        }

        if(!parser->expect(r, TokenType::RightCurlyBrace)) {
            return nullptr;
        }

        if(!parser->expect(r, TokenType::Catch)) {
            return nullptr;
        }

        IdentifierExprNode *catchErr{};
        if(parser->peek(r, TokenType::LParenthesis)) {
            parser->consume(r);
            // catch() 空参数列表合法(无异常变量绑定)
            if(parser->peek(r, TokenType::RParenthesis)) {
                parser->consume(r);
            } else {
                auto *exprNode = parser->parseExpression(r, false);
                if(!exprNode)
                    return nullptr;

                catchErr = dynamic_cast<IdentifierExprNode *>(exprNode);

                if(!catchErr) {
                    parser->error(r, "catch() only is identifier", *exprNode);
                    return nullptr;
                }

                if(!parser->expect(r, TokenType::RParenthesis)) {
                    return nullptr;
                }
            }
        }

        if(!parser->expect(r, TokenType::LeftCurlyBrace)) {
            return nullptr;
        }

        auto *catchBlock = parser->astBuilder()->makeNode<BlockStmtNode>();
        if(!parser->parseScope(r, catchBlock, TokenType::RightCurlyBrace)) {
            return nullptr;
        }

        if(!parser->expect(r, TokenType::RightCurlyBrace)) {
            return nullptr;
        }

        auto *tryStmtNode = parser->astBuilder()->makeNode<TryStmtNode>(catchErr, tryBlock, catchBlock);
        tryStmtNode->location.start(token->location.start());
        tryStmtNode->location.end(catchBlock->location.end());

        return tryStmtNode;
    }

    StmtNode *IfStmtParser::parse(Result &r, Parser *parser, Token *token) const {
        const auto *test = createExpressionNode(r, parser);

        if(!test)
            return nullptr;

        auto *body = parser->parseStatement(r, true);

        if(!body)
            return nullptr;

        auto *bodyScope = dynamic_cast<BlockStmtNode *>(body);

        if(!bodyScope) {
            bodyScope = parser->astBuilder()->makeNode<BlockStmtNode>();
            bodyScope->childrens.push_back(parser->astBuilder()->makeNode<StmtDeclNode>(body));
        }

        auto *ifNode = parser->astBuilder()->makeNode<IfStmtNode>(test, bodyScope);

        ifNode->location.start(token->location.start());
        ifNode->location.end(ifNode->body->location.end());

        if(parser->peek(r, TokenType::Else)) {
            Token elseToken{};
            parser->consume(r, elseToken);

            auto *elseBody = parser->parseStatement(r, true);

            if(!elseBody)
                return nullptr;

            auto *elseBodyScope = dynamic_cast<BlockStmtNode *>(elseBody);

            if(!elseBodyScope) {
                elseBodyScope = parser->astBuilder()->makeNode<BlockStmtNode>();
                elseBodyScope->childrens.push_back(parser->astBuilder()->makeNode<StmtDeclNode>(elseBody));
            }
            ifNode->elseBody = elseBodyScope;

            ifNode->location.end(ifNode->elseBody->location.end());
        }

        return ifNode;
    }

    StmtNode *SwitchStmtParser::parse(Result &r, Parser *parser, Token *token) const {
        const auto *test = createExpressionNode(r, parser);

        if(!test)
            return nullptr;

        auto *switchNode = parser->astBuilder()->makeNode<SwitchStmtNode>(test);
        switchNode->location.start(token->location.start());

        auto *scope = parser->astBuilder()->makeNode<BlockStmtNode>();
        scope->location.start(test->location.end());

        if(!parser->peek(r, TokenType::LeftCurlyBrace)) {
            parser->error(r, "switch expected token '{'", *token);
            return nullptr;
        }

        parser->consume(r);

        Vec<ExprNode *> matchCases;

        // tjs.y:483 switch 体内是普通 block，case/default 都是标签语句，无“default
        // 必须在最后”的限制。这里按标签逐个收集，default 之后的 case 继续归入
        // default 体（与标签式语义一致）。
        while(parser->peek(r, TokenType::Case) || parser->peek(r, TokenType::Default)) {
            const bool isDefault = parser->peek(r, TokenType::Default);
            Token labelToken{};
            parser->consume(r, labelToken);

            if(!isDefault) {
                auto *node = parser->parseExpression(r, true);
                if(!node) {
                    parser->error(r, "case expected expression", *token);
                    return nullptr;
                }
                matchCases.push_back(node);
            }

            if(!parser->peek(r, TokenType::Colon)) {
                parser->error(r, isDefault ? "switch default branch expected ':'" : "case expected ':'", *token);
                return nullptr;
            }

            Token colonToken{};
            parser->consume(r, colonToken);

            auto *caseScope = parser->astBuilder()->makeNode<BlockStmtNode>();
            caseScope->location.start(colonToken.location.start());

            while(!parser->peek(r, TokenType::Case) && !parser->peek(r, TokenType::Default) &&
                  !parser->peek(r, TokenType::RightCurlyBrace)) {
                DeclNode *declNode = parser->parseDeclaration(r);
                if(!declNode)
                    return nullptr;
                caseScope->childrens.push_back(declNode);
            }

            if(!caseScope->childrens.empty())
                caseScope->location.end(caseScope->childrens.back()->location.end());

            if(isDefault) {
                // 合并相邻 default 标签（多个 default 标签共享同一段语句）
                if(!switchNode->defaultBody)
                    switchNode->defaultBody = caseScope;
                else
                    for(auto *child : caseScope->childrens)
                        switchNode->defaultBody->childrens.push_back(child);
                continue;
            }

            if(caseScope->childrens.empty())
                continue;

            switchNode->matches.emplace_back(std::move(matchCases), caseScope);
            matchCases = {};
        }

        Token closeToken{};
        parser->consume(r, closeToken);

        if(closeToken != TokenType::RightCurlyBrace) {
            return nullptr;
        }

        scope->location.end(closeToken.location.end());
        switchNode->location.end(scope->location.end());

        return switchNode;
    }

    StmtNode *DoWhileStmtParser::parse(Result &r, Parser *parser, Token *token) const {
        auto *body = parser->parseStatement(r, true);
        if(!body)
            return nullptr;

        auto *bodyScope = dynamic_cast<BlockStmtNode *>(body);
        if(!bodyScope) {
            bodyScope = parser->astBuilder()->makeNode<BlockStmtNode>();
            bodyScope->childrens.push_back(parser->astBuilder()->makeNode<StmtDeclNode>(body));
        }

        if(!parser->expect(r, TokenType::While))
            return nullptr;
        const auto *test = createExpressionNode(r, parser);
        if(!test)
            return nullptr;
        if(!parser->expect(r, TokenType::SemiColon))
            return nullptr;

        const auto node = parser->astBuilder()->makeNode<DoWhileStmtNode>(bodyScope, test);
        node->location.start(token->location.start());
        node->location.end(token->location.end());
        return node;
    }

    StmtNode *ForStmtParser::parse(Result &r, Parser *parser, Token *token) const {
        if(!parser->expect(r, TokenType::LParenthesis))
            return nullptr;

        DeclNode *initDecl{ nullptr };
        bool initAteSemiColon = false;
        if(!parser->peek(r, TokenType::SemiColon)) {
            // TJS2 语法（tjs.y for_first_clause）：for 首子句可以是 var/const 声明或表达式；
            // var/const 声明解析会连同结尾的 ';' 一起消费
            if(parser->peek(r, TokenType::Var) || parser->peek(r, TokenType::Const)) {
                initDecl = parser->parseDeclaration(r);
                initAteSemiColon = true;
                if(!initDecl)
                    return nullptr;
            } else {
                auto *expr = parser->parseExpression(r, true);
                if(!expr)
                    return nullptr;
                initDecl =
                    parser->astBuilder()->makeNode<StmtDeclNode>(parser->astBuilder()->makeNode<ExprStmtNode>(expr));
            }
        }
        if(!initAteSemiColon && !parser->expect(r, TokenType::SemiColon))
            return nullptr;

        ExprNode *condExpr{ nullptr };
        if(!parser->peek(r, TokenType::SemiColon)) {
            condExpr = parser->parseExpression(r, true);
            if(!condExpr)
                return nullptr;
        }
        if(!parser->expect(r, TokenType::SemiColon))
            return nullptr;

        ExprNode *stepExpr{ nullptr };
        if(!parser->peek(r, TokenType::RParenthesis)) {
            stepExpr = parser->parseExpression(r, true);
            if(!stepExpr)
                return nullptr;
        }
        if(!parser->expect(r, TokenType::RParenthesis))
            return nullptr;

        auto *body = parser->parseStatement(r, true);
        if(!body)
            return nullptr;

        auto *bodyScope = dynamic_cast<BlockStmtNode *>(body);
        if(!bodyScope) {
            bodyScope = parser->astBuilder()->makeNode<BlockStmtNode>();
            bodyScope->childrens.push_back(parser->astBuilder()->makeNode<StmtDeclNode>(body));
        }

        const auto node = parser->astBuilder()->makeNode<ForStmtNode>(initDecl, condExpr, stepExpr, bodyScope);
        node->location.start(token->location.start());
        node->location.end(token->location.end());
        return node;
    }

    StmtNode *WithStmtParser::parse(Result &r, Parser *parser, Token *token) const {
        if(!parser->expect(r, TokenType::LParenthesis))
            return nullptr;

        const auto *expr = parser->parseExpression(r, true);
        if(!expr) {
            parser->error(r, "with expects an object expression", *token);
            return nullptr;
        }
        if(!parser->expect(r, TokenType::RParenthesis))
            return nullptr;

        auto *body = parser->parseStatement(r, true);
        if(!body)
            return nullptr;

        auto *bodyScope = dynamic_cast<BlockStmtNode *>(body);
        if(!bodyScope) {
            bodyScope = parser->astBuilder()->makeNode<BlockStmtNode>();
            bodyScope->childrens.push_back(parser->astBuilder()->makeNode<StmtDeclNode>(body));
        }

        auto *withNode = parser->astBuilder()->makeNode<WithStmtNode>(expr, bodyScope);
        withNode->location.start(token->location.start());
        withNode->location.end(token->location.end());
        return withNode;
    }

    StmtNode *WhileStmtParser::parse(Result &r, Parser *parser, Token *token) const {
        const auto *test = createExpressionNode(r, parser);
        if(!test)
            return nullptr;

        auto *body = parser->parseStatement(r, true);
        if(!body)
            return nullptr;

        auto *bodyScope = dynamic_cast<BlockStmtNode *>(body);
        if(!bodyScope) {
            bodyScope = parser->astBuilder()->makeNode<BlockStmtNode>();
            bodyScope->childrens.push_back(parser->astBuilder()->makeNode<StmtDeclNode>(body));
        }

        const auto whileNode = parser->astBuilder()->makeNode<WhileStmtNode>(test, bodyScope);

        whileNode->location.start(token->location.start());
        whileNode->location.end(token->location.end());

        return whileNode;
    }

    StmtNode *BreakStmtParser::parse(Result &r, Parser *parser, Token *token) const {
        if(!parser->expect(r, TokenType::SemiColon))
            return nullptr;

        return parser->astBuilder()->makeNode<BreakStmtNode>();
    }

    StmtNode *ContinueStmtParser::parse(Result &r, Parser *parser, Token *token) const {
        if(!parser->expect(r, TokenType::SemiColon))
            return nullptr;

        return parser->astBuilder()->makeNode<ContinueStmtNode>();
    }

    StmtNode *ReturnStmtParser::parse(Result &r, Parser *parser, Token *token) const {
        if(!parser->peek(r, TokenType::SemiColon)) {
            const auto expr = parser->parseExpression(r, true);

            if(!parser->expect(r, TokenType::SemiColon))
                return nullptr;
            return parser->astBuilder()->makeNode<ReturnStmtNode>(expr);
        }

        if(!parser->expect(r, TokenType::SemiColon))
            return nullptr;

        return parser->astBuilder()->makeNode<ReturnStmtNode>(nullptr);
    }

    StmtNode *ThrowStmtParser::parse(Result &r, Parser *parser, Token *token) const {
        // tjs.y throw : "throw" expr ";"（expr 含 comma_expr 与后缀 if）；
        // 操作数以整表达式解析，此前挂前缀运算符路径时 throw "W" + x
        // 被读作 (throw "W") + x，throw 不产值导致取值失败
        const auto expr = parser->parseExpression(r, true);
        if(!expr) {
            if(!r.isFailed())
                parser->error(r, "throw expects an expression", *token, "parse.invalid-expression");
            return nullptr;
        }

        if(!parser->expect(r, TokenType::SemiColon))
            return nullptr;

        const auto throwExpr = parser->astBuilder()->makeNode<PrefixUnaryExprNode>(*token, expr);
        auto *statementNode = parser->astBuilder()->makeNode<ExprStmtNode>(throwExpr);
        // 语句位置取 throw 关键字：未捕获异常的报错行:列指向语句起点
        statementNode->location = token->location;
        return statementNode;
    }

    StmtNode *DebuggerStmtParser::parse(Result &r, Parser *parser, Token *token) const {
        if(!parser->expect(r, TokenType::SemiColon))
            return nullptr;

        return parser->astBuilder()->makeNode<DebuggerStmtNode>(*token);
    }

    // 分号已由 parseStatement 消费；空语句复用空 BlockStmtNode，IRGenerator 不产出指令
    StmtNode *EmptyStmtParser::parse(Result &, Parser *parser, Token *token) const {
        auto *empty = parser->astBuilder()->makeNode<BlockStmtNode>();
        empty->location.start(token->location.start());
        empty->location.end(token->location.end());
        return empty;
    }

    /**
     * 中缀二目运算符解析
     *
     * @param r 结果
     * @param parser root解析器
     * @param lhs 左AstNode
     * @param token 符号
     * @return 一个二目运算AstNode
     */
    ExprNode *BinaryOperatorInfixParser::parse(Result &r, Parser *parser, ExprNode *lhs, Token *token) const {
        const auto associativePrecedence =
            static_cast<Precedence>(static_cast<u8>(_precedence) - (_isRightAssociative ? 1 : 0));

        const auto rhs = parser->parseExpression(r, true, associativePrecedence);
        if(!rhs) {
            if(!r.isFailed())
                parser->error(r, "binary operator expects right-hand-side expression", *token,
                              "parse.invalid-expression");
            return nullptr;
        }

        const auto binOpNode =
            parser->astBuilder()->makeNode<BinaryExprNode>(Token{ AssignToken::strip(token->type()) }, lhs, rhs);

        if(!_withAssignment)
            return binOpNode;

        if(AssignToken::support(token->type())) {
            return parser->astBuilder()->makeNode<AssignExprNode>(lhs, binOpNode);
        }

        return parser->astBuilder()->makeNode<AssignExprNode>(lhs, rhs);
    }

    ExprNode *ProcCallInfixParser::parse(Result &r, Parser *parser, ExprNode *lhs, Token *token) const {
        // tjs.y:721 `func_call_expr: priority_expr "(" call_arg_list ")"`：
        // 任意优先级表达式都能作被调用者——下标结果 cx[r](...)、调用结果 f()()、
        // 后缀求值 ("expr"!)()。旧脚本按名分派依赖这种写法。
        (void)token;
        const auto procCallExprNode = parser->astBuilder()->makeNode<ProcCallExprNode>(lhs);

        if(!parser->peek(r, TokenType::RParenthesis)) {
            if(!parseArguments(r, parser, procCallExprNode)) {
                return nullptr;
            }
        }

        if(!parser->expect(r, TokenType::RParenthesis))
            return nullptr;

        return procCallExprNode;
    }

    ExprNode *TernaryInfixParser::parse(Result &r, Parser *parser, ExprNode *lhs, Token *token) const {
        // tjs.y: cond_expr "?" cond_expr ":" cond_expr —— 三元两侧都是 cond_expr，
        // 不含逗号表达式。允许逗号会把 %[ a: c ? x : y, b: z ] 的下一对键值吞进
        // else 分支（旧脚本的字典字面量依赖此边界）。
        const auto expr1 = parser->parseExpression(r, false);
        if(!expr1) {
            if(!r.isFailed())
                parser->error(r, "expected expression left", *token, "parse.invalid-expression");
            return nullptr;
        }

        if(!parser->expect(r, TokenType::Colon)) {
            return nullptr;
        }

        const auto expr2 = parser->parseExpression(r, false);

        if(!expr2) {
            if(!r.isFailed())
                parser->error(r, "expected expression right", *token, "parse.invalid-expression");
            return nullptr;
        }

        const auto ternaryExpr = parser->astBuilder()->makeNode<TernaryExprNode>(lhs, expr1, expr2);
        ternaryExpr->location = token->location;
        ternaryExpr->location.end(expr2->location.end());
        return ternaryExpr;
    }

    ExprNode *ConstValPrefixParser::parse(Result &, Parser *parser, Token *token) const {
        return parser->astBuilder()->makeNode<ValueExprNode>(*token);
    }

    // tjs.y:659 `"new" func_call_expr`：new 的操作数必须是调用。裸 `new A`（无括号）
    // 原版为语法错误（实测 "syntax error, unexpected ;"），此处对齐；后缀
    // Dot/Index 已剥壳豁免——`new A().m` / `new A()[0]` 等价 (new A()).m
    static bool isNewOperandCallable(const ExprNode *node) {
        for(;;) {
            if(dynamic_cast<const ProcCallExprNode *>(node))
                return true;
            if(const auto *bin = dynamic_cast<const BinaryExprNode *>(node);
               bin && bin->token.type() == TokenType::Dot) {
                node = bin->lhs;
                continue;
            }
            if(const auto *index = dynamic_cast<const IndexExprNode *>(node)) {
                node = index->lhs;
                continue;
            }
            return false;
        }
    }

    ExprNode *UnaryOperatorPrefixParser::parse(Result &r, Parser *parser, Token *token) const {
        const auto *rhs = parser->parseExpression(r, true, _precedence);
        if(!rhs) {
            if(!r.isFailed())
                parser->error(r, "unary operator expects right-hand-side expression", *token,
                              "parse.invalid-expression");
            return nullptr;
        }

        if(token->type() == TokenType::New && !isNewOperandCallable(rhs)) {
            parser->error(r, "operator new expects a call: new ClassName(...)", *token);
            return nullptr;
        }

        const auto node = parser->astBuilder()->makeNode<PrefixUnaryExprNode>(*token, rhs);

        return node;
    }

    ExprNode *IdentifierPrefixParser::parse(Result &r, Parser *parser, Token *token) const {
        return parser->astBuilder()->makeNode<IdentifierExprNode>(*token);
    }

    ExprNode *InternalIdentifierPrefixParser::parse(Result &r, Parser *parser, Token *token) const {
        return parser->astBuilder()->makeNode<InternalIdentifierExprNode>(*token);
    }

    // 常量容器使用独立文法：元素仅为字面量、带符号字面量或嵌套常量容器。
    static ExprNode *parseConstantElement(Result &r, Parser *parser) {
        Token token;
        parser->consume(r, token);
        if(token.type() == TokenType::ConstVal || token.type() == TokenType::Void || token.type() == TokenType::Null)
            return parser->astBuilder()->makeNode<ValueExprNode>(token);
        if(token.type() == TokenType::Plus || token.type() == TokenType::Minus) {
            Token value;
            if(!parser->peek(r, TokenType::ConstVal) && !parser->peek(r, TokenType::Null)) {
                parser->error(r, "constant sign expects a literal", token);
                return nullptr;
            }
            parser->consume(r, value);
            return parser->astBuilder()->makeNode<PrefixUnaryExprNode>(
                token, parser->astBuilder()->makeNode<ValueExprNode>(value));
        }
        if(token.type() == TokenType::LParenthesis && parser->peek(r, TokenType::Const))
            return S_ParenthesizedPrefixParser.parse(r, parser, &token);
        parser->error(r, "constant container expects a literal", token);
        return nullptr;
    }

    ExprNode *ParenthesizedPrefixParser::parse(Result &r, Parser *parser, Token *token) const {
        if(parser->peek(r, TokenType::Const)) {
            parser->consume(r);
            if(!parser->expect(r, TokenType::RParenthesis))
                return nullptr;
            const bool dictionary = parser->peek(r, TokenType::Percent);
            if(dictionary)
                parser->consume(r);
            if(!parser->expect(r, TokenType::LBracket))
                return nullptr;
            auto *array = dictionary ? nullptr : parser->astBuilder()->makeNode<ArrayLiteralNode>();
            auto *dict = dictionary ? parser->astBuilder()->makeNode<DictLiteralNode>() : nullptr;
            if(array) {
                array->isConstant = true;
                array->location = token->location;
            }
            if(dict) {
                dict->isConstant = true;
                dict->location = token->location;
            }
            // const_dic_elm_list 的空产生式允许首对之前有一个逗号。
            const bool leadingPair = dictionary && parser->peek(r, TokenType::Comma);
            if(leadingPair)
                parser->consume(r);
            if(leadingPair || !parser->peek(r, TokenType::RBracket)) {
                do {
                    ExprNode *key{};
                    if(dictionary) {
                        if(!parser->peek(r, TokenType::ConstVal) && !parser->peek(r, TokenType::Null)) {
                            parser->error(r, "constant dictionary expects a literal key", *token);
                            return nullptr;
                        }
                        key = parseConstantElement(r, parser);
                        // tjs.y:853 const_dic_elm 写作 T_CONSTVAL "," T_CONSTVAL，成立前提是
                        // 旧 tjsLex.cpp 将 => 词法成 T_COMMA；本解析器把 => 映射为 GtOrEqual
                        // （见 Lexer::matchOperator），键值分隔符须同时接受 => 与 ","，
                        // 配对之间仍以 "," 分隔
                        if(parser->peek(r, TokenType::GtOrEqual))
                            parser->consume(r);
                        else if(!parser->expect(r, TokenType::Comma))
                            return nullptr;
                    }
                    auto *value = parseConstantElement(r, parser);
                    if(!value)
                        return nullptr;
                    if(dict)
                        dict->pairs.emplace_back(key, value);
                    else
                        array->elements.push_back(value);
                    if(!parser->peek(r, TokenType::Comma))
                        break;
                    parser->consume(r);
                } while(true);
            }
            if(!parser->expect(r, TokenType::RBracket))
                return nullptr;
            return dict ? static_cast<ExprNode *>(dict) : static_cast<ExprNode *>(array);
        }
        // (int)x / (real)x / (string)x —— TJS 的括号内类型转换写法;
        // 语料中亦有 (int x) 无括号变体(test_variant.tjs),两种都接受
        if(parser->peek(r, TokenType::Int) || parser->peek(r, TokenType::Real) || parser->peek(r, TokenType::String)) {
            Token castToken;
            parser->consume(r, castToken);
            // TJS 语法为 (int)expr —— 右括号在目标表达式之前;
            // 若括号内直接跟表达式((int tmp)),则右括号在表达式之后
            if(!parser->peek(r, TokenType::RParenthesis) && !parser->peek(r, TokenType::LParenthesis)) {
                // (int expr) 形态:表达式在括号内
                const auto *inner = parser->parseExpression(r, true, Precedence::prefix);
                if(!inner) {
                    parser->error(r, "type cast expects expression", *token);
                    return nullptr;
                }
                if(!parser->expect(r, TokenType::RParenthesis)) {
                    return nullptr;
                }
                auto *castNode = parser->astBuilder()->makeNode<PrefixUnaryExprNode>(castToken, inner);
                castNode->location = token->location;
                return castNode;
            }
            // (int)expr 形态:右括号在目标表达式之前
            if(!parser->expect(r, TokenType::RParenthesis)) {
                return nullptr;
            }
            const auto *rhs = parser->parseExpression(r, true, Precedence::prefix);
            if(!rhs) {
                parser->error(r, "type cast expects expression", *token);
                return nullptr;
            }
            auto *castNode = parser->astBuilder()->makeNode<PrefixUnaryExprNode>(castToken, rhs);
            castNode->location = token->location;
            return castNode;
        }

        // 解析括号内的表达式
        auto *expr = parser->parseExpression(r, true);
        if(!expr) {
            parser->error(r, "expected expression inside parentheses", *token);
            return nullptr;
        }

        // 期望右括号
        if(!parser->expect(r, TokenType::RParenthesis)) {
            return nullptr;
        }

        return expr;
    }

    ExprNode *FunctionPrefixParser::parse(Result &r, Parser *parser, Token *token) const {
        auto *functionExprNode = parser->astBuilder()->makeNode<FunctionExprNode>();

        // it's ok
        // function {
        // }
        if(parser->peek(r, TokenType::LParenthesis)) {
            if(!parseParameters(r, parser, functionExprNode->parameters, *token)) {
                return nullptr;
            }
        }

        // 返回值类型注解（tjs.y func_expr_def：func_decl_arg_opt variable_type block）
        parseTypeAnnotation(r, parser, *token);

        if(!parser->peek(r, TokenType::LeftCurlyBrace)) {
            parser->error(r, "function expect {", *token);
            return nullptr;
        }

        auto *body = dynamic_cast<BlockStmtNode *>(parser->parseStatement(r, true));

        if(!body)
            return nullptr;

        functionExprNode->body = body;
        functionExprNode->location = body->location;

        return functionExprNode;
    }

    ExprNode *UnaryInfixParser::parse(Result &r, Parser *parser, ExprNode *lhs, Token *token) const {
        // tjs.y:685-686 对 priority_expr 允许 ++/--，下标表达式也是 priority_expr
        // （`_object[key]++`）。标识符、点号成员与下标都是合法左值。
        const bool assignable = dynamic_cast<IdentifierExprNode *>(lhs) != nullptr ||
            dynamic_cast<IndexExprNode *>(lhs) != nullptr ||
            (dynamic_cast<BinaryExprNode *>(lhs) != nullptr &&
             dynamic_cast<BinaryExprNode *>(lhs)->token == TokenType::Dot);
        if(!assignable) {
            parser->error(r, "suffix unary expect identifier", *token);
            return nullptr;
        }

        auto *suffixUnaryExprNode = parser->astBuilder()->makeNode<SuffixUnaryExprNode>(*token, lhs);
        return suffixUnaryExprNode;
    }

    ExprNode *IsvalidInfixParser::parse(Result &r, Parser *parser, ExprNode *lhs, Token *token) const {
        // tjs.y: incontextof_expr "isvalid" —— 任意表达式都能做有效性检查。
        // 旧脚本使用 `this isvalid` / `obj.member isvalid` / `expr isvalid`。
        (void)r;
        return parser->astBuilder()->makeNode<SuffixUnaryExprNode>(*token, lhs);
    }

    ExprNode *PostfixEvalInfixParser::parse(Result &r, Parser *parser, ExprNode *lhs, Token *token) const {
        // TJS 后缀 `!`（即时求值）：A 为任意表达式，语义在 IRGen/VM 侧（EvalStr）
        auto *suffixUnaryExprNode = parser->astBuilder()->makeNode<SuffixUnaryExprNode>(*token, lhs);
        return suffixUnaryExprNode;
    }

    ExprNode *SuffixIfInfixParser::parse(Result &r, Parser *parser, ExprNode *lhs, Token *token) const {
        // TJS 后缀条件: `lhs if cond`。语义(参考旧版 tjsInterCodeGen T_IF):
        // cond 为真才求值 lhs,整个表达式值为 void;降糖为 cond ? lhs : void
        const auto *cond = parser->parseExpression(r, true);
        if(!cond) {
            parser->error(r, "suffix if expects condition expression", *token);
            return nullptr;
        }

        // else 分支为 void(默认构造 Token 为 None 值类型,生成 void)
        const auto *voidValue = parser->astBuilder()->makeNode<ValueExprNode>(Token{});
        return parser->astBuilder()->makeNode<TernaryExprNode>(cond, lhs, voidValue);
    }

    ExprNode *IndexInfixParser::parse(Result &r, Parser *parser, ExprNode *lhs, Token *token) const {
        // 下标访问 expr[index]：通用路径（数组整数下标/字典键/字符串字符），
        // 由 GetIndex/SetIndex 指令按操作数类型分派
        const auto *index = parser->parseExpression(r, true);
        if(!index) {
            parser->error(r, "index access expects an expression", *token);
            return nullptr;
        }

        if(!parser->expect(r, TokenType::RBracket)) {
            return nullptr;
        }

        auto *indexNode = parser->astBuilder()->makeNode<IndexExprNode>(lhs, index);
        indexNode->location = token->location;
        return indexNode;
    }

    ExprNode *ArrayLiteralPrefixParser::parse(Result &r, Parser *parser, Token *token) const {
        // [e1, e2, ...]（tjs.y inline_array）：元素为 expr_no_comma，允许空元素
        // （占 void）与尾逗号
        auto *arrayNode = parser->astBuilder()->makeNode<ArrayLiteralNode>();
        arrayNode->location = token->location;

        if(parser->peek(r, TokenType::RBracket)) {
            parser->consume(r);
            return arrayNode;
        }

        while(true) {
            if(parser->peek(r, TokenType::Comma)) {
                // 空元素（占位 void）
                arrayNode->elements.push_back(nullptr);
                parser->consume(r);
            } else if(parser->peek(r, TokenType::RBracket)) {
                // 尾逗号后的空元素占 void，元素表到此终止，由外层 consume ']'
                arrayNode->elements.push_back(nullptr);
                break;
            } else {
                auto *elm = parser->parseExpression(r, false);
                if(!elm) {
                    parser->error(r, "array literal expects element expression", *token);
                    return nullptr;
                }
                arrayNode->elements.push_back(elm);
                if(!parser->peek(r, TokenType::Comma))
                    break;
                parser->consume(r);
            }
        }

        if(!parser->expect(r, TokenType::RBracket)) {
            return nullptr;
        }
        return arrayNode;
    }

    ExprNode *DictLiteralPrefixParser::parse(Result &r, Parser *parser, Token *token) const {
        // %[k1 => v1, sym : v2, ...]（tjs.y inline_dic）：键值对支持
        // "expr => expr"（TJS2 新写法）与 "symbol : expr"（旧写法），允许尾逗号
        if(!parser->expect(r, TokenType::LBracket)) {
            return nullptr;
        }
        auto *dictNode = parser->astBuilder()->makeNode<DictLiteralNode>();
        dictNode->location = token->location;

        if(parser->peek(r, TokenType::RBracket)) {
            parser->consume(r);
            return dictNode;
        }

        while(true) {
            bool consumedSeparator = false;
            // "sym : v" 形式（tjs.y dic_elm 的 T_SYMBOL ":" 分支）：symbol 直接作为
            // 键字符串字面量，不解析为变量引用（双 token 前瞻区分）
            ExprNode *key{};
            if(parser->peek(r, TokenType::Identifier) && parser->peekAt(r, 2, TokenType::Colon)) {
                Token sym{};
                parser->consume(r, sym);
                parser->consume(r); // ':'
                consumedSeparator = true;
                key = parser->astBuilder()->makeNode<ValueExprNode>(Token{ TokenType::ConstVal, sym.getString() });
            }
            if(!key) {
                // => 借用 GtOrEqual token：key 解析 floor 用 relational，
                // 阻止 k 后的 >= 被当作比较运算符吸进 key 表达式
                key = parser->parseExpression(r, false, Precedence::relational);
                if(!key) {
                    parser->error(r, "dictionary literal expects a key", *token);
                    return nullptr;
                }
            }

            if(!consumedSeparator) {
                // => 分隔符在当前 Lexer 中映射为 GtOrEqual，
                // 由字典字面量上下文区分
                if(!parser->expect(r, TokenType::GtOrEqual)) {
                    return nullptr;
                }
            }

            auto *value = parser->parseExpression(r, false);
            if(!value) {
                parser->error(r, "dictionary literal expects a value", *token);
                return nullptr;
            }
            dictNode->pairs.emplace_back(key, value);

            if(!parser->peek(r, TokenType::Comma))
                break;
            parser->consume(r); // 允许尾逗号
            if(parser->peek(r, TokenType::RBracket))
                break;
        }

        if(!parser->expect(r, TokenType::RBracket)) {
            return nullptr;
        }
        return dictNode;
    }

    ExprNode *RegexLiteralPrefixParser::parse(Result &, Parser *parser, Token *token) const {
        // lexer 产出的 RegExp token 已携带模式文本
        auto *node = parser->astBuilder()->makeNode<RegexLiteralExprNode>(*token);
        return node;
    }

    ExprNode *DotPrefixParser::parse(Result &r, Parser *parser, Token *token) const {
        // .member 裸词链（with 上下文成员访问；无 with 时基座为 global——TJS2 顶层
        // 裸词链语义）。产出 Dot(WithBase, member)，后续 .b.c 由普通 Dot 中缀续链
        auto *base = parser->astBuilder()->makeNode<WithBaseExprNode>(*token);
        auto *member = parser->parseExpression(r, true, Precedence::postfix);
        if(!member) {
            parser->error(r, "with-dot expects member name", *token);
            return nullptr;
        }
        if(!dynamic_cast<const IdentifierExprNode *>(member)) {
            parser->error(r, "with-dot expects identifier", *token);
            return nullptr;
        }
        auto *node = parser->astBuilder()->makeNode<BinaryExprNode>(Token{ TokenType::Dot }, base, member);
        node->location = token->location;
        node->location.end(member->location.end());
        return node;
    }
} // namespace cial::syntax
