#include "Introspection.h"

#include <algorithm>
#include <cctype>
#include <iterator>
#include <optional>
#include <sstream>
#include <unordered_set>

#include "core/AST.h"
#include "core/common.h"

namespace roxal {

std::string docFromAnnotations(const std::vector<ptr<ast::Annotation>>& annotations)
{
    std::string doc;
    for (const auto& annotation : annotations) {
        if (!annotation || annotation->name != "doc")
            continue;
        for (const auto& arg : annotation->args) {
            auto text = dynamic_ptr_cast<ast::Str>(arg.second);
            if (!text)
                continue;
            if (!doc.empty())
                doc += "\n";
            doc += toUTF8StdString(text->str);
        }
    }
    return doc;
}

std::string CallableSignature::doc() const
{
    if (!function)
        return {};
    if (!function->doc.isEmpty())
        return toUTF8StdString(function->doc);
    return docFromAnnotations(function->annotations);
}

int CallableSignature::line() const
{
    if (!function)
        return 0;
    int best = 0;
    for (const auto& a : function->annotations)
        if (a && (best == 0 || a->interval.first.line < best))
            best = a->interval.first.line;
    if (best > 0)
        return best;
    if (function->chunk && !function->chunk->code.empty())
        return function->chunk->getLine(0);
    return 0;
}

std::string declaredTypeName(const Value& declaredType)
{
    Value value = declaredType.strongRef();
    if (value.isNil())
        return "any";
    if (isEnumType(value))
        return toUTF8StdString(static_cast<ObjObjectType*>(value.asObj())->name);

    if (isObjectType(value)) {
        auto* type = asObjectType(value);
        return toUTF8StdString(type->name);
    }

    if (isTypeSpec(value)) {
        auto* typeSpec = asTypeSpec(value);
        if (typeSpec->typeValue == ValueType::Object ||
            typeSpec->typeValue == ValueType::Actor) {
            auto* obj = asObjectType(value);
            return toUTF8StdString(obj->name);
        }
        return to_string(typeSpec->typeValue);
    }

    if (isModuleType(value)) {
        auto* module = asModuleType(value);
        if (module->name.isEmpty())
            return "module";
        return toUTF8StdString(module->name);
    }

    return value.typeName();
}

bool isCallableValue(const Value& value)
{
    return isClosure(value) || isFunction(value) ||
           isBoundMethod(value) || isBoundNative(value) ||
           isNative(value) || isOverloadSet(value);
}

std::vector<CallableSignature> signaturesOf(const Value& callable)
{
    auto ofFunction = [](ObjFunction* function) {
        return CallableSignature{
            function->funcType.has_value() ? function->funcType.value() : nullptr, function };
    };

    if (isClosure(callable))
        return { ofFunction(asFunction(asClosure(callable)->function)) };
    if (isFunction(callable))
        return { ofFunction(asFunction(callable)) };
    if (isBoundMethod(callable))
        return signaturesOf(asBoundMethod(callable)->method);
    if (isOverloadSet(callable)) {
        std::vector<CallableSignature> all;
        for (const auto& closure : asOverloadSet(callable)->closures)
            if (isClosure(closure))
                all.push_back(ofFunction(asFunction(asClosure(closure)->function)));
        return all;
    }

    CallableSignature signature { nullptr, nullptr };
    if (isBoundNative(callable)) {
        ObjBoundNative* bound = asBoundNative(callable);
        if (isFunction(bound->declFunction))
            signature = ofFunction(asFunction(bound->declFunction));
        if (!signature.funcType)
            signature.funcType = bound->funcType;
    }
    else if (isNative(callable))
        signature.funcType = asNative(callable)->funcType;
    if (!signature.funcType && !signature.function)
        return {};
    return { signature };
}

ObjObjectType* resolveDeclaredType(ObjFunction* function, const ustring& name)
{
    if (!function)
        return nullptr;

    std::vector<ustring> parts;
    for (int32_t start = 0; start <= name.length(); ) {
        int32_t dot = name.indexOf(ustring("."), start);
        int32_t end = dot < 0 ? name.length() : dot;
        parts.push_back(ustring(name.tempSubString(start, end - start)));
        start = end + 1;
    }

    auto nestedIn = [](ObjObjectType* outer, const ustring& part) {
        auto it = outer->nestedTypes.find(part.hashCode());
        return it == outer->nestedTypes.end() ? Value::nilVal() : it->second.type.strongRef();
    };

    // The first part: in a method, a type nested in the method's, or that type
    // itself (which, if nested, isn't a name of the module); else a name of
    // the module.
    Value found = Value::nilVal();
    Value module = function->moduleType.strongRef();
    if (auto* owner = asDeclaredType(function->ownerType.strongRef())) {
        found = nestedIn(owner, parts[0]);
        if (found.isNil() && owner->name == parts[0])
            found = Value::objRef(owner);
    }
    if (found.isNil() && isModuleType(module))
        found = asModuleType(module)->vars.load(parts[0]).value_or(Value::nilVal());

    for (size_t i = 1; i < parts.size() && !found.isNil(); ++i) {
        if (isModuleType(found))
            found = asModuleType(found)->vars.load(parts[i]).value_or(Value::nilVal());
        else if (auto* outer = asDeclaredType(found))
            found = nestedIn(outer, parts[i]);
        else
            found = Value::nilVal();
    }
    return asDeclaredType(found);
}

Value typeValueOf(const ptr<type::Type>& type, ObjFunction* function)
{
    if (!type)
        return Value::nilVal();
    if (type->obj.has_value()) {
        ObjObjectType* declared = resolveDeclaredType(function, type->obj->name);
        return declared ? Value::objRef(declared) : Value::nilVal();
    }
    auto valueType = builtinToValueType(type->builtin);
    bool isGeneric = type->builtin == type::BuiltinType::Object || type->builtin == type::BuiltinType::Actor;
    return valueType.has_value() && !isGeneric ? Value::typeSpecVal(valueType.value()) : Value::nilVal();
}

bool typeAcceptsNil(const Value& declaredType)
{
    return !isTypeSpec(declaredType) || asTypeSpec(declaredType)->typeValue == ValueType::Nil
        || isNilAcceptableTargetType(asTypeSpec(declaredType)->typeValue);
}

namespace {

std::string memberDoc(ObjObjectType* type, const ustring& name)
{
    auto it = type->memberDocs.find(name.hashCode());
    return it == type->memberDocs.end() ? "" : toUTF8StdString(it->second);
}

TypeMember memberForProperty(const ObjObjectType::Property& property)
{
    TypeMember member;
    member.kind = property.isConst ? TypeMember::Kind::Const : TypeMember::Kind::Field;
    member.name = property.name;
    member.value = property.initialValue;
    member.declaredType = property.type.strongRef();
    member.acceptsNil = property.acceptsNil || typeAcceptsNil(member.declaredType);
    return member;
}

// A property with accessors is compiled to methods __get_<name> and
// __set_<name>, and unless it is an interface's, a private property _<name>
// that has the declared type and initial value.
const ustring getterPrefix("__get_");
const ustring setterPrefix("__set_");

bool isAccessorMethod(const ustring& name)
{
    return name.startsWith(getterPrefix) || name.startsWith(setterPrefix);
}

ObjObjectType* parentOf(ObjObjectType* type)
{
    return isObjectType(type->superType) ? asObjectType(type->superType) : nullptr;
}

const ObjObjectType::Method* findMethod(ObjObjectType* type, const ustring& name)
{
    const int32_t hash = name.hashCode();
    for (ObjObjectType* t = type; t; t = parentOf(t))
        if (const auto* method = t->firstOverload(hash))
            return method;
    return nullptr;
}

// The public accessor property `name`, or nothing if the type has none.
std::optional<TypeMember> memberForAccessors(ObjObjectType* type, const ustring& name,
                                             const ObjObjectType::Property* backing)
{
    const auto* getter = findMethod(type, getterPrefix + name);
    const auto* setter = findMethod(type, setterPrefix + name);
    const auto* either = getter ? getter : setter;
    if (!either || either->access != ast::Access::Public)
        return std::nullopt;
    TypeMember member;
    if (backing)
        member = memberForProperty(*backing);
    else if (getter) {
        auto signatures = signaturesOf(getter->closure);
        if (!signatures.empty() && signatures.front().funcType
            && !signatures.front().funcType->func->returnTypes.empty())
            member.declaredType = typeValueOf(signatures.front().funcType->func->returnTypes.front(),
                                              signatures.front().function);
        member.acceptsNil = typeAcceptsNil(member.declaredType);
    }
    member.name = name;
    member.readOnly = setter == nullptr;
    if (member.readOnly)
        member.value = Value::nilVal();   // the getter decides
    return member;
}

} // namespace

std::vector<TypeMember> fieldsOf(ObjObjectType* type)
{
    std::vector<TypeMember> fields;
    std::unordered_set<int32_t> accessors;   // names seen
    auto addAccessors = [&](const ustring& name, const ObjObjectType::Property* backing) {
        if (accessors.contains(name.hashCode()))
            return;
        if (auto member = memberForAccessors(type, name, backing)) {
            accessors.insert(name.hashCode());
            fields.push_back(std::move(*member));
        }
    };
    for (int32_t hash : type->propertyOrder) {
        auto it = type->properties.find(hash);
        if (it == type->properties.end())
            continue;
        const auto& property = it->second;
        if (property.access == ast::Access::Public)
            fields.push_back(memberForProperty(property));
        else if (property.name.startsWith("_") && property.name.length() > 1)
            addAccessors(ustring(property.name.tempSubString(1)), &property);
    }
    // an interface's
    std::vector<ustring> names;
    for (ObjObjectType* t = type; t; t = parentOf(t))
        for (const auto& [hash, set] : t->methods)
            if (!set.overloads.empty() && isAccessorMethod(set.overloads.front().name))
                names.push_back(ustring(set.overloads.front().name.tempSubString(getterPrefix.length())));
    std::sort(names.begin(), names.end());
    for (const auto& name : names)
        addAccessors(name, nullptr);
    for (auto& field : fields)
        field.doc = memberDoc(type, field.name);
    return fields;
}

namespace {

// The public methods of `type` and its parents, one member per name.
std::vector<TypeMember> methodsOf(ObjObjectType* type)
{
    std::vector<ObjObjectType*> chain;   // from the type up
    for (ObjObjectType* t = type; t; t = parentOf(t))
        chain.push_back(t);

    std::unordered_set<int32_t> seen;
    std::vector<std::vector<TypeMember>> perType;
    for (ObjObjectType* t : chain) {
        std::vector<TypeMember> methods;
        for (const auto& [hash, set] : t->methods) {
            if (!seen.insert(hash).second)
                continue;
            TypeMember member;
            member.kind = TypeMember::Kind::Method;
            bool isPublic = false;
            for (const auto& method : set.overloads) {
                if (method.access != ast::Access::Public || isAccessorMethod(method.name))
                    continue;
                isPublic = true;
                member.name = method.name;
                for (const auto& signature : signaturesOf(method.closure))
                    member.signatures.push_back(signature);
            }
            if (isPublic)
                methods.push_back(std::move(member));
        }
        auto line = [](const TypeMember& m) { return m.signatures.empty() ? 0 : m.signatures.front().line(); };
        std::sort(methods.begin(), methods.end(), [&](const TypeMember& a, const TypeMember& b) {
            int la = line(a), lb = line(b);
            return la != lb ? la < lb : a.name < b.name;
        });
        perType.push_back(std::move(methods));
    }

    std::vector<TypeMember> all;
    for (auto it = perType.rbegin(); it != perType.rend(); ++it)
        std::move(it->begin(), it->end(), std::back_inserter(all));
    return all;
}

// A method's signature as one line; with more overloads, the first and how
// many more there are.
std::string describeSignatures(const std::vector<CallableSignature>& signatures)
{
    if (signatures.empty() || !signatures.front().funcType)
        return {};
    std::string text = signatures.front().funcType->toString();
    if (signatures.size() > 1)
        text += " (+" + std::to_string(signatures.size() - 1) + " overload"
              + (signatures.size() > 2 ? "s)" : ")");
    return text;
}

} // namespace

std::vector<TypeMember> membersOf(ObjObjectType* type)
{
    if (!type)
        return {};

    std::vector<TypeMember> members = fieldsOf(type);

    auto methods = methodsOf(type);
    std::move(methods.begin(), methods.end(), std::back_inserter(members));

    auto addSorted = [&](std::vector<TypeMember>& some, auto less) {
        std::sort(some.begin(), some.end(), less);
        std::move(some.begin(), some.end(), std::back_inserter(members));
    };

    std::vector<TypeMember> nestedTypes;
    for (const auto& [hash, nested] : type->nestedTypes)
        if (nested.access == ast::Access::Public)
            nestedTypes.push_back({ .kind = TypeMember::Kind::NestedType, .name = nested.name,
                                    .value = nested.type.strongRef() });
    addSorted(nestedTypes, [](const TypeMember& a, const TypeMember& b) { return a.name < b.name; });

    std::vector<TypeMember> enumValues;
    for (const auto& [hash, label] : type->enumLabelValues)
        enumValues.push_back({ .kind = TypeMember::Kind::EnumValue, .name = label.first,
                               .value = label.second });
    addSorted(enumValues, [](const TypeMember& a, const TypeMember& b) {
        int16_t va = a.value.asEnum(), vb = b.value.asEnum();
        return va != vb ? va < vb : a.name < b.name;
    });

    for (auto& member : members)
        if (member.kind == TypeMember::Kind::Method)
            member.doc = member.signatures.empty() ? "" : member.signatures.front().doc();
        else if (member.kind == TypeMember::Kind::NestedType)
            member.doc = toUTF8StdString(asDeclaredType(member.value)->doc);
        else if (member.kind == TypeMember::Kind::EnumValue)
            member.doc = memberDoc(type, member.name);
    return members;
}

std::string describeValueType(const Value& value, std::string* docOut)
{
    if (docOut)
        docOut->clear();

    if (isCallableValue(value)) {
        auto signatures = signaturesOf(value);
        if (docOut && !signatures.empty())
            *docOut = signatures.front().doc();
        std::string text = describeSignatures(signatures);
        if (!text.empty())
            return text;
        if (isNative(value))
            return "<native fn>";
        if (isBoundNative(value))
            return "<native method>";
        return "function";
    }

    if (isModuleType(value)) {
        auto* module = asModuleType(value);
        if (module->name.isEmpty())
            return "module";
        return std::string("module ") + toUTF8StdString(module->name);
    }

    if (isObjectInstance(value)) {
        auto* type = asObjectType(asObjectInstance(value)->instanceType);
        return std::string("object ") + toUTF8StdString(type->name);
    }

    if (isActorInstance(value)) {
        auto* type = asObjectType(asActorInstance(value)->instanceType);
        return std::string("actor ") + toUTF8StdString(type->name);
    }

    if (isObjectType(value)) {
        auto* type = asObjectType(value);
        return std::string("type ") + toUTF8StdString(type->name);
    }

    if (isTypeSpec(value)) {
        auto* typeSpec = asTypeSpec(value);
        if (typeSpec->typeValue == ValueType::Object ||
            typeSpec->typeValue == ValueType::Actor) {
            auto* obj = asObjectType(value);
            return std::string("type ") + toUTF8StdString(obj->name);
        }
        return to_string(typeSpec->typeValue);
    }

    return value.typeName();
}

std::vector<SymbolEntry> collectModuleEntries(ObjModuleType* module)
{
    std::vector<SymbolEntry> entries;
    if (!module)
        return entries;

    auto snapshot = module->vars.snapshot();
    entries.reserve(snapshot.size());
    for (const auto& nameValue : snapshot) {
        if (nameValue.first.isEmpty())
            continue;
        SymbolEntry entry;
        entry.name = toUTF8StdString(nameValue.first);
        entry.type = describeValueType(nameValue.second, &entry.doc);
        entries.push_back(std::move(entry));
    }
    std::sort(entries.begin(), entries.end(),
              [](const SymbolEntry& a, const SymbolEntry& b) {
                  return a.name < b.name;
              });
    return entries;
}

std::vector<SymbolEntry> collectFieldEntries(ObjObjectType* type)
{
    std::vector<SymbolEntry> entries;
    if (type)
        for (const auto& field : fieldsOf(type)) {
            std::string typeName = declaredTypeName(field.declaredType);
            if (field.acceptsNil && !typeAcceptsNil(field.declaredType))
                typeName += " or nil";
            entries.push_back({ toUTF8StdString(field.name), typeName, field.doc });
        }
    return entries;
}

std::vector<SymbolEntry> collectPropertyEntries(ObjObjectType* type,
                                                size_t maxEntries)
{
    std::vector<SymbolEntry> entries;
    if (!type)
        return entries;

    for (int32_t hash : type->propertyOrder) {
        if (entries.size() >= maxEntries)
            break;
        auto it = type->properties.find(hash);
        if (it == type->properties.end())
            continue;
        const auto& property = it->second;
        if (property.access != ast::Access::Public)
            continue;

        SymbolEntry entry;
        entry.name = toUTF8StdString(property.name);
        entry.type = declaredTypeName(property.type);
        entries.push_back(std::move(entry));
    }
    return entries;
}

std::vector<SymbolEntry> collectMethodEntries(ObjObjectType* type)
{
    std::vector<SymbolEntry> entries;
    if (!type)
        return entries;
    for (const auto& method : methodsOf(type)) {
        if (method.signatures.empty()) {
            entries.push_back({ toUTF8StdString(method.name), "<abstract>", "" });
            continue;
        }
        for (const auto& signature : method.signatures)
            entries.push_back({ toUTF8StdString(method.name),
                                signature.funcType ? signature.funcType->toString() : "function",
                                signature.doc() });
    }
    std::stable_sort(entries.begin(), entries.end(),
                     [](const SymbolEntry& a, const SymbolEntry& b) { return a.name < b.name; });
    return entries;
}

std::string formatSymbolEntries(const std::vector<SymbolEntry>& entries,
                                size_t indent,
                                size_t maxLineLength,
                                const std::string& emptyPlaceholder)
{
    auto collapseWhitespace = [](const std::string& text) {
        std::string result;
        result.reserve(text.size());
        bool lastWasSpace = false;
        for (char ch : text) {
            char normalized = ch;
            if (ch == '\n' || ch == '\r' || ch == '\t')
                normalized = ' ';
            if (std::isspace(static_cast<unsigned char>(normalized))) {
                if (!lastWasSpace) {
                    result.push_back(' ');
                    lastWasSpace = true;
                }
            } else {
                result.push_back(normalized);
                lastWasSpace = false;
            }
        }
        return trim(result);
    };

    auto formatLine = [&](const SymbolEntry& entry) {
        std::string base = entry.name.empty()
                               ? entry.type
                               : entry.name + ": " + entry.type;
        if (entry.doc.empty())
            return base;

        std::string sanitized = collapseWhitespace(entry.doc);
        std::string line = base + " - " + sanitized;
        if (line.size() <= maxLineLength)
            return line;

        size_t baseline = base.size() + 3;
        if (maxLineLength <= baseline + 3)
            return base + " - ...";
        size_t allowed = maxLineLength - baseline - 3;
        if (allowed > sanitized.size())
            allowed = sanitized.size();
        std::string truncated = sanitized.substr(0, allowed);
        return base + " - " + truncated + "...";
    };

    std::ostringstream out;
    std::string prefix(indent, ' ');
    if (entries.empty()) {
        out << prefix << emptyPlaceholder << "\n";
        return out.str();
    }
    for (const auto& entry : entries)
        out << prefix << formatLine(entry) << "\n";
    return out.str();
}

} // namespace roxal
