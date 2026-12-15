#pragma once

#include <cassert>
#include <set>

#include <core/AST.h>
#include <core/types.h>

namespace roxal {


struct VarInfo {
    ptr<type::Type> type;           // null when not known
    bool explicitType { false };    // declared, so the variable keeps this type
    bool isConst { false };
};

struct ScopeInfo {
    enum class Kind { Module, TypeBody, Function, Block };

    Kind kind { Kind::Block };
    bool strict { false };
    std::map<ustring, VarInfo> symbols;
};

class TypeDeducer : public ast::ASTVisitor
{
public:
    TypeDeducer() {}

    void setReplMode(bool repl) { replMode = repl; }

    virtual TraversalOrder traversalOrder() const;

    virtual std::any visit(ptr<ast::File> ast);
    virtual std::any visit(ptr<ast::SingleInput> ast);
    virtual std::any visit(ptr<ast::Annotation> ast);
    virtual std::any visit(ptr<ast::Import> ast);
    virtual std::any visit(ptr<ast::TypeDecl> ast);
    virtual std::any visit(ptr<ast::FuncDecl> ast);
    virtual std::any visit(ptr<ast::VarDecl> ast);
    virtual std::any visit(ptr<ast::PropertyAccessor> ast);
    virtual std::any visit(ptr<ast::Suite> ast);
    virtual std::any visit(ptr<ast::ExpressionStatement> ast);
    virtual std::any visit(ptr<ast::ReturnStatement> ast);
    virtual std::any visit(ptr<ast::BreakStatement> ast);
    virtual std::any visit(ptr<ast::ContinueStatement> ast);
    virtual std::any visit(ptr<ast::JumpStatement> ast);
    virtual std::any visit(ptr<ast::LabelStatement> ast);
    virtual std::any visit(ptr<ast::IfStatement> ast);
    virtual std::any visit(ptr<ast::WhileStatement> ast);
    virtual std::any visit(ptr<ast::ForStatement> ast);
    virtual std::any visit(ptr<ast::WhenStatement> ast);
    virtual std::any visit(ptr<ast::UntilStatement> ast);
    virtual std::any visit(ptr<ast::AdheringIfStatement> ast);
    virtual std::any visit(ptr<ast::TryStatement> ast);
    virtual std::any visit(ptr<ast::MatchStatement> ast);
    virtual std::any visit(ptr<ast::WithStatement> ast);
    virtual std::any visit(ptr<ast::RaiseStatement> ast);
    virtual std::any visit(ptr<ast::AssertStatement> ast);
    virtual std::any visit(ptr<ast::Function> ast);
    virtual std::any visit(ptr<ast::Parameter> ast);
    virtual std::any visit(ptr<ast::Assignment> ast);
    virtual std::any visit(ptr<ast::BinaryOp> ast);
    virtual std::any visit(ptr<ast::UnaryOp> ast);
    virtual std::any visit(ptr<ast::Variable> ast);
    virtual std::any visit(ptr<ast::Call> ast);
    virtual std::any visit(ptr<ast::Range> ast);
    virtual std::any visit(ptr<ast::Index> ast);
    virtual std::any visit(ptr<ast::LambdaFunc> ast);
    virtual std::any visit(ptr<ast::Literal> ast);
    virtual std::any visit(ptr<ast::Bool> ast);
    virtual std::any visit(ptr<ast::Str> ast);
    virtual std::any visit(ptr<ast::StrInterp> ast);
    virtual std::any visit(ptr<ast::Type> ast);
    virtual std::any visit(ptr<ast::Num> ast);
    virtual std::any visit(ptr<ast::SuffixedNum> ast);
    virtual std::any visit(ptr<ast::SuffixedStr> ast);
    virtual std::any visit(ptr<ast::List> ast);
    virtual std::any visit(ptr<ast::Vector> ast);
    virtual std::any visit(ptr<ast::Matrix> ast);
    virtual std::any visit(ptr<ast::Dict> ast);

    bool hasType(ptr<ast::AST> ast) const { return ast->existsAttr("type"); }

    ptr<type::Type> typeAttr(ptr<ast::AST> ast) {
        #ifdef DEBUG_BUILD
        assert(hasType(ast));
        #endif
        return std::any_cast<ptr<type::Type>>(ast->attrs["type"]);
    }

private:
    std::vector<ScopeInfo> scopes;
    std::vector<ast::TypeDecl::Kind> typeKindStack; // tracks enclosing type declarations
    bool replMode { false };
    bool replScopeInitialized { false };

    bool inActorScope() const { return !typeKindStack.empty() && typeKindStack.back() == ast::TypeDecl::Kind::Actor; }

    void pushScope(ScopeInfo::Kind kind, bool strict);
    void popScope();
    bool currentStrict() const;
    // A null type declares a name whose type isn't known, which still hides an
    // outer variable of that name.
    void declareVar(const ustring& name, ptr<type::Type> type, bool explicitType, bool isConst = false);
    std::optional<VarInfo> lookupVar(const ustring& name) const;

    // The type named in source, as declared; null when it isn't known here (it
    // is declared further down, or in another module).
    ptr<type::Type> declaredType(const ast::TypeName& name) const;
    // A reference to the type named in source.
    ptr<type::Type> typeReference(const ast::TypeName& name) const;

    // Note that the variables assigned by an assignment to `lhs` may from now
    // on hold values of another type.
    void noteAssigned(const ptr<ast::Expression>& lhs);
    std::any deduceBinaryOp(const ptr<ast::BinaryOp>& ast);

    // Undeclared variables assigned before their declaration was seen.
    std::set<ustring> assignedEarly;
};


}
