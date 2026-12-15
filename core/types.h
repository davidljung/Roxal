 #pragma once

#include <variant>
#include <optional>
#include <map>

#include <core/common.h>
#include <core/memory.h>


//
// Representations of Roxal types

namespace roxal::type {



enum class BuiltinType {
    Nil,
    Bool, Byte, Number, Int, Real, Decimal,
    String, Range, Enum,
    List, Dict,
    Vector, Matrix, Signal, Tensor,
    Orient,
    Func,
    Object, Actor,
    Type,
    Event
};

// Member visibility.
enum class Access : uint8_t { Public = 0, Private = 1 };

// A declared type: a builtin, or a (possibly dotted) type name.  Deliberately
// the same variant a parsed declaration's type is represented by, so one can be
// stored here without conversion.
using DeclaredType = std::variant<BuiltinType, std::vector<ustring>>;

// What a type declares under one member name.  Covers properties, methods,
// nested type names and synthesized accessor entries alike -- hence a flat
// name -> info record rather than Type::ObjectType's split property and method
// lists.
struct MemberInfo {
    Access access { Access::Public };
    ustring owner;                            // type that declared it
    bool isConst { false };
    std::optional<DeclaredType> propType;     // declared type, for typed properties
};

std::string to_string(BuiltinType t);
std::optional<BuiltinType> builtinTypeFromName(const std::string& name);

// True when nil is a valid coercion target for this builtin type.
// Mirrors isNilAcceptableTargetType(ValueType) in compiler/Value.h — the
// reference-identity types (handles whose "no value yet" state is meaningful).
inline bool isNilAcceptableTargetBuiltinType(BuiltinType t) {
    switch (t) {
        case BuiltinType::String:
        case BuiltinType::List:
        case BuiltinType::Dict:
        case BuiltinType::Object:
        case BuiltinType::Actor:
        case BuiltinType::Signal:
        case BuiltinType::Event:
        case BuiltinType::Func:
        case BuiltinType::Tensor:
            return true;
        default:
            return false;
    }
}

// check if a value of builtin type `from` can be converted to builtin type
// `to` using the same rules as `toType` in compiler/Value.cpp. The strict flag
// determines whether strict conversions are required (as per conversions.md).
bool convertibleTo(BuiltinType from, BuiltinType to, bool strict=true);

// Check if a value of sourceType is acceptable where targetType is expected,
// without any conversion. For builtin types: identity only. For object/actor
// types: identity or sourceType is a subtype (extends/implements) of targetType.
// This is distinct from convertibleTo() which checks if conversion is possible.
// Note: for object/actor types, this only checks the BuiltinType-level match
// (Object==Object, Actor==Actor). Full inheritance checking requires runtime
// ObjObjectType access — see VM::isTypeAssignable() for the complete check.
bool isAssignableFrom(BuiltinType target, BuiltinType source);


// How far a type deduced for an expression can be relied on.  Compile time only.
struct Deduction {
    bool reassigned { false };   // of an undeclared variable, which may by now hold a value of another type
    bool mayBeSubtype { false }; // the declared type of a variable or property: the object may be of a subtype

    std::vector<ptr<Deduction>> basis; // what it was deduced from, and so is no more reliable than

    // The value is of this type or a subtype of it.
    bool reliable() const;
    // The value is of exactly this type.
    bool exact() const;
};


struct Type {
    Type() {}
    Type(BuiltinType bt) : builtin(bt) {}

    struct FuncType {
        FuncType() : isProc(false) {}

        struct ParamType {
            ParamType() {}
            ParamType(const ustring& n) : name(n) {
                nameHashCode = name.hashCode();
            }
            ustring name;
            int32_t nameHashCode; // hashCode() of above (for use at runtime)
            std::optional<ptr<Type>> type;
            bool hasDefault = false;
            bool variadic = false;  // true if ...name syntax (collects remaining positional args)
            bool acceptsNil = false;  // nil may be passed whatever the type, to mean "not given";
                                      // only native functions made from a schema say so
        };

        bool isProc; // proc or func?
        std::vector<std::optional<ParamType>> params;
        std::vector<ptr<Type>> returnTypes; // if specified and not a proc

        std::string toString() const;

        // Returns true if this function has a variadic parameter (must be last param)
        bool hasVariadic() const {
            return !params.empty() &&
                   params.back().has_value() &&
                   params.back().value().variadic;
        }
    };

    struct ObjectType { // Object or Actor type
        ustring name;

        // True for the description made from a type's declaration.  False for
        // a reference to a type, which has only the name: the members below
        // being empty then says nothing about the type.
        bool complete { false };

        std::optional<ptr<Type>> extends;
        std::vector<ptr<Type>> implements;

       struct PropType {
            PropType() {}
            PropType(const ustring& n) : name(n) {
                nameHashCode = name.hashCode();
            }
            ustring name;
            int32_t nameHashCode; // hashCode() of above (for use at runtime)
            std::optional<ptr<Type>> type;
            bool hasDefault;
            Access access { Access::Public };

            // Property accessor flags
            // If true, accessing this property calls __get_<name>() or __set_<name>(value)
            bool hasGetter { false };
            bool hasSetter { false };
        };

        std::vector<PropType> properties;

        // Compile-time view of a method on this type. The numeric
        // methodModifiers bits match ast::MethodModifier (Implicit,
        // StatementAction, Abstract); we use uint8_t here to avoid a
        // circular dependency on AST.h. Populated by TypeDeducer.
        struct MethodInfo {
            MethodInfo() {}
            MethodInfo(const ustring& n, ptr<FuncType> ft)
              : name(n), funcType(std::move(ft)) {}
            ustring name;
            ptr<FuncType>      funcType;
            uint8_t            methodModifiers = 0;
            Access             access = Access::Public;
        };
        std::vector<MethodInfo> methods;

        std::string toString() const;
    };

    struct EnumType {
        ustring name;
        std::optional<ptr<Type>> extends;
        std::vector<std::pair<ustring, int32_t>> values;
    };

    BuiltinType builtin;
    bool isConst { false };  // type is const-qualified (e.g. const List, const O)

    std::optional<FuncType> func;   // if Func
    std::optional<ObjectType> obj;  // if Object or Actor
    std::optional<EnumType> enumer;  // if Enum

    // Compile time only (neither is serialized):

    // For a reference by name, the type its declaration made, when that was
    // known where the reference appears.
    ptr<Type> declaration;

    // For the type deduced for an expression; null when it is certain.
    ptr<Deduction> deduction;

    bool reliable() const { return !deduction || deduction->reliable(); }
    bool exact() const { return !deduction || deduction->exact(); }

    // The full description of an object or actor type, through the declaration
    // for a reference; null when it isn't known.
    const ObjectType* objectDetails() const;

    std::string toString() const;
};


struct LexicalScope {
    // func name for func scope, object/actor type name for object/actor type decl scope
    ustring name;

    // symbols declared in this scope (and type if known)
    std::map<ustring, std::optional<ptr<Type>>> symbols;
};


}
