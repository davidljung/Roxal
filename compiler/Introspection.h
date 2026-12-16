#pragma once

#include <string>
#include <vector>

#include "Value.h"
#include "Object.h"

namespace roxal {

struct SymbolEntry {
    std::string name;
    std::string type;
    std::string doc;
};

// ---- what a value or type declares, as data --------------------------------
// help(), the inspect module, REPL completion and the debugger all describe
// values from these, so that they agree.

// One overload of a callable: its function type, and the ObjFunction behind it
// when there is one (for its name, doc, annotations and source position).  A
// native method carries both -- the function is the stub or generated function
// it was registered from -- but a native function registered on its own has
// only a type.
struct CallableSignature {
    ptr<type::Type> funcType;   // null when nothing declares one
    ObjFunction* function;      // null for a bare native

    bool isProc() const { return funcType && funcType->func.has_value() && funcType->func->isProc; }
    // The function's doc string, else the text of its @doc annotations.
    std::string doc() const;
    // The line it is declared on, or 0 if unknown: that of an annotation when
    // it has one, as these sit directly above the declaration.
    int line() const;
};

// Includes overload sets.
bool isCallableValue(const Value& value);

// Every overload of a callable, one entry each.  A native that declares no
// signature has none, so it yields nothing.
std::vector<CallableSignature> signaturesOf(const Value& callable);

// The text of the @doc annotations among these.
std::string docFromAnnotations(const std::vector<ptr<ast::Annotation>>& annotations);

// Object, actor, interface or enum types.
inline bool isDeclaredType(const Value& value) { return isObjectType(value) || isEnumType(value); }

inline ObjObjectType* asDeclaredType(const Value& value)
{
    return isDeclaredType(value) ? static_cast<ObjObjectType*>(value.asObj()) : nullptr;
}

// The type that `name` (`T`, `mod.T` or `Outer.T`) has where `function` is
// declared, in its type or module; null when it isn't known there.
ObjObjectType* resolveDeclaredType(ObjFunction* function, const ustring& name);

// A parameter's or return type in `function`'s signature, as a value: nil when
// its name can't be resolved.
Value typeValueOf(const ptr<type::Type>& type, ObjFunction* function);

// Whether nil converts to a declared type; nil for none declared, which it does.
bool typeAcceptsNil(const Value& declaredType);

struct TypeMember {
    enum class Kind { Field, Const, Method, NestedType, EnumValue };

    Kind kind { Kind::Field };
    ustring name;
    // Field: what a new object has (that is stored: a getter may give another),
    // or nil if it is read-only.  Const, EnumValue: the value.  NestedType: the
    // type.  Method: nil, as it has no value without an object.
    Value value { Value::nilVal() };
    Value declaredType { Value::nilVal() };   // Field, Const: the declared type, or nil
    bool readOnly { false };   // Field: it has a getter but no setter
    bool acceptsNil { false };   // Field: nil can be assigned to it
    std::vector<CallableSignature> signatures;   // Method: one per overload
    std::string doc;   // Method: the first overload's
};

// The fields and consts among the public members of a type, as in membersOf().
std::vector<TypeMember> fieldsOf(ObjObjectType* type);

// The public members of a type, with those it inherits: fields and consts in
// declaration order, the parent's first; methods, the parent's first and each
// type's by line, then name; nested types by name; enum values by number.  A
// method that a type declares hides the parent's of that name.  A property with
// accessors is a field, whatever the methods that implement it.
std::vector<TypeMember> membersOf(ObjObjectType* type);

// A declared type as written: its name, or "any" for nil.
std::string declaredTypeName(const Value& declaredType);


// ---- one line each, for listings -------------------------------------------


std::string describeValueType(const Value& value, std::string* docOut = nullptr);

std::vector<SymbolEntry> collectModuleEntries(ObjModuleType* module);
// A type's fields and consts, as membersOf() has them.
std::vector<SymbolEntry> collectFieldEntries(ObjObjectType* type);
// The properties an object stores, which the debugger can read without running
// any code: so not those with accessors.
// maxEntries bounds the walk for bounded-work consumers (debugger previews);
// default collects everything.
std::vector<SymbolEntry> collectPropertyEntries(ObjObjectType* type,
                                                size_t maxEntries = (size_t)-1);
std::vector<SymbolEntry> collectMethodEntries(ObjObjectType* type);

std::string formatSymbolEntries(const std::vector<SymbolEntry>& entries,
                                size_t indent = 0,
                                size_t maxLineLength = 100,
                                const std::string& emptyPlaceholder = "<no symbols>");

} // namespace roxal
