#ifdef ROXAL_ENABLE_GRPC

#include "ProtoAdapter.h"
#include "VM.h"
#include "WellKnownTypes.h"

#include <google/protobuf/text_format.h>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/tokenizer.h>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <google/protobuf/compiler/parser.h>
#include <google/protobuf/descriptor.pb.h>

#include <algorithm>
#include <sstream>
#include <memory>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <stdexcept>

using namespace google::protobuf;
using namespace google::protobuf::io;
using namespace google::protobuf::compiler;

class ErrorPrinter : public MultiFileErrorCollector {
public:
    ErrorPrinter() = default;

    void AddError(const std::string& filename, int line, int column,
                  const std::string& message) override {
        std::string errorMsg = "Error in " + filename + " at line " +
                               std::to_string(line) + " and column " +
                               std::to_string(column) + ": " + message;
        roxal::VM::emitDiagnostic(errorMsg, roxal::OutputSeverity::Error,
                                  "grpc.proto");
    }

    void AddWarning(const std::string& filename, int line, int column,
                    const std::string& message) override {
        roxal::VM::emitDiagnostic(
            "warning " + filename + " " + std::to_string(line) + " " +
                std::to_string(column) + " " + message,
            roxal::OutputSeverity::Warning, "grpc.proto");
    }
};

using namespace roxal;

namespace {

class SilentErrorCollector : public ErrorCollector {
public:
    void AddError(int, ColumnNumber, const std::string&) override {}
};

// The package a proto file declares: "" when it declares none, or when it
// can't be read or parsed (importing it reports why).
std::string protoPackage(const std::string& diskFile)
{
    std::ifstream in(diskFile);
    if (!in)
        return {};
    IstreamInputStream input(&in);
    SilentErrorCollector errors;
    Tokenizer tokenizer(&input, &errors);
    Parser parser;
    parser.RecordErrorsTo(&errors);
    FileDescriptorProto file;
    return parser.Parse(&tokenizer, &file) ? file.package() : std::string {};
}

} // namespace

ProtoAdapter::ProtoAdapter(const std::string& proto_path)
{
    if (!proto_path.empty())
        addProtoSearchPath(proto_path);

    m_errorPrinter = std::unique_ptr<ErrorPrinter>(new ErrorPrinter());
    // As protobuf's Importer sets them up, with the well-known types as a fallback.
    m_wellKnownTypes = wellKnownProtoTypes();
    m_database = std::make_unique<SourceTreeDescriptorDatabase>(&m_sourceTree, m_wellKnownTypes.get());
    m_pool = std::make_unique<DescriptorPool>(m_database.get(), m_database->GetValidationErrorCollector());
    m_pool->EnforceWeakDependencies(true);
    m_database->RecordErrorsTo(m_errorPrinter.get());
    m_dynfactory = std::unique_ptr<DynamicMessageFactory>(new DynamicMessageFactory());
}

ProtoAdapter::~ProtoAdapter() = default;

std::string ProtoAdapter::canonicalPath(const std::string& path) const
{
    try {
        return std::filesystem::weakly_canonical(path).string();
    } catch (...) {
        return path;
    }
}

void ProtoAdapter::addProtoSearchPath(const std::string& path)
{
    std::lock_guard<std::recursive_mutex> lk(m_mutex);
    if (path.empty())
        return;

    auto canonical = canonicalPath(path);
    if (canonical.empty())
        return;

    if (std::find(m_searchPaths.begin(), m_searchPaths.end(), canonical) == m_searchPaths.end()) {
        m_searchPaths.push_back(canonical);
        m_sourceTree.MapPath("", canonical);
    }
}

// The descriptor pool knows a file only by the name it was imported under, so
// that must be the name other proto files import it by: its path relative to a
// search path ("rcs/v1/timestamp.proto"), as with protoc's -I. Importing it by
// another name as well would define its symbols twice.
//
// Search paths can nest (a Roxal module folder holding a proto tree), giving a
// file several names. Then the name whose folders match the file's package
// (rcs.v1 -> rcs/v1/) wins, as protobuf's style guide lays files out; failing
// that, the name from the first search path. A file outside every search path
// has its own folder added, and is imported by its bare name.
std::string ProtoAdapter::importNameFor(const std::string& protoFile)
{
    const std::string diskFile = canonicalPath(protoFile);
    const std::filesystem::path disk(diskFile);

    std::vector<std::string> names;   // in search order
    for (const auto& root : m_searchPaths) {
        const auto relative = disk.lexically_relative(root);
        if (!relative.empty() && *relative.begin() != "..")
            names.push_back(relative.generic_string());
    }
    if (names.empty()) {
        if (disk.has_parent_path())
            addProtoSearchPath(disk.parent_path().string());
        return disk.filename().string();
    }

    std::string name = names.front();
    if (names.size() > 1) {
        std::string packageFolder = protoPackage(diskFile);
        std::replace(packageFolder.begin(), packageFolder.end(), '.', '/');
        for (const auto& candidate : names) {
            if (std::filesystem::path(candidate).parent_path().generic_string() == packageFolder) {
                name = candidate;
                break;
            }
        }
    }

    // An earlier search path may hold another file under the same name, which
    // importing the name would load instead.
    std::string found;
    if (m_sourceTree.VirtualFileToDiskFile(name, &found) && canonicalPath(found) != diskFile) {
        logError("Proto file " + diskFile + " is shadowed by " + found
                 + ", found first on the proto search path as " + name);
        return {};
    }
    return name;
}


std::string ProtoAdapter::getFullMethodName(const std::string& methodName) const
{
    std::lock_guard<std::recursive_mutex> lk(m_mutex);
    for (const auto* service : m_serviceList) {
        if (!service) continue;
        for (int j = 0; j < service->method_count(); j++) {
            const auto* methodDesc = service->method(j);
            if (nameMatch(methodDesc->full_name(), methodName))
                return methodDesc->full_name();
        }
    }
    logError("Cannot find full method name for " + methodName);
    return "";
}

//--- RPC Methods ---//

std::string ProtoAdapter::getFullMessageName(const std::string& message) const
{
    std::lock_guard<std::recursive_mutex> lk(m_mutex);
    for (const auto* service : m_serviceList) {
        if (!service) continue;
        const auto* fileDesc = service->file();

        for (int j = 0; j < fileDesc->message_type_count(); j++) {
            const auto* desc = fileDesc->message_type(j);

            if (nameMatch(desc->full_name(), message))
                return desc->full_name();
        }
    }

    logError("Cannot find full message name for " + message);
    return "";
}


std::string ProtoAdapter::getFormattedMethodName(const std::string& methodName) const
{
    std::string fullName = getFullMethodName(methodName);
    size_t last_dot = fullName.find_last_of('.');
    if (last_dot != std::string::npos) {
        fullName[last_dot] = '/';
    }
    fullName.insert(fullName.begin(), '/');
    return fullName;
}

std::string ProtoAdapter::getMessageNameFromMethod(const std::string& methodName, bool isRequest)
{
    std::lock_guard<std::recursive_mutex> lk(m_mutex);
    std::string fullName = getFullMethodName(methodName);
    const DescriptorPool* pool = m_pool.get();

    const auto* method = pool->FindMethodByName(fullName);

    if (!method) {
        logError("Method not found: " + methodName);
        return "";
    }

    return isRequest ? method->input_type()->full_name() : method->output_type()->full_name();
}


// The comment on a declaration: the one above it, else the one after it.
template<typename Desc>
static std::string commentOn(const Desc* declaration)
{
    google::protobuf::SourceLocation location;
    if (!declaration->GetSourceLocation(&location))
        return {};
    // "// text" arrives as " text"
    std::istringstream comment(location.leading_comments.empty() ? location.trailing_comments
                                                                 : location.leading_comments);
    std::string text, line;
    while (std::getline(comment, line)) {
        if (!line.empty() && line.front() == ' ')
            line.erase(0, 1);
        line.erase(line.find_last_not_of(" \t\r") + 1);
        if (!text.empty() || !line.empty())
            text += line + "\n";
    }
    text.erase(text.find_last_not_of('\n') + 1);
    return text;
}


ProtoAdapter::FileTypes ProtoAdapter::allocateObjects(const std::string& protoFile)
{
    std::lock_guard<std::recursive_mutex> lk(m_mutex);

    FileTypes types;
    const std::string importName = importNameFor(protoFile);
    if (importName.empty())
        return types;

    auto* file_desc = m_pool->FindFileByName(importName);

    if (!file_desc) {
        logError("Unable to import proto file: " + protoFile);
        return types;
    }

    registerTypes(file_desc);
    m_lastPackage = file_desc->package();

    auto addTypes = [&](const FileDescriptor* file, std::vector<Value>& to) {
        for (int e = 0; e < file->enum_type_count(); ++e)
            to.push_back(declForFullName(file->enum_type(e)->full_name()));
        for (int m = 0; m < file->message_type_count(); ++m)
            to.push_back(declForFullName(file->message_type(m)->full_name()));
    };
    addTypes(file_desc, types.own);

    std::vector<const FileDescriptor*> files { file_desc };   // breadth first
    std::unordered_set<const FileDescriptor*> seen { file_desc };
    for (size_t f = 0; f < files.size(); ++f)
        for (int d = 0; d < files[f]->dependency_count(); ++d)
            if (const auto* imported = files[f]->dependency(d); seen.insert(imported).second) {
                files.push_back(imported);
                addTypes(imported, types.imported);
            }
    return types;
}

void ProtoAdapter::registerTypes(const google::protobuf::FileDescriptor* file_desc)
{
    if (!m_filesWithTypes.insert(file_desc->name()).second)
        return;

    for (int d = 0; d < file_desc->dependency_count(); ++d)
        registerTypes(file_desc->dependency(d));

    // topLevel: an enum of the file, which is a name of the module.  An enum
    // declared inside a message is known only through that message's type.
    auto registerEnum = [&](const EnumDescriptor* enumDesc, bool topLevel) {
        if (!enumDesc)
            return;

        // Skip if already registered
        if (m_declByFullName->find(enumDesc->full_name()) != m_declByFullName->end())
            return;

        Value declVal = Value::objectTypeVal(toUnicodeString(enumDesc->name()), false, false, true);
        ObjObjectType* enumObj = asObjectType(declVal);
        enumObj->doc = toUnicodeString(commentOn(enumDesc));

        for (int v = 0; v < enumDesc->value_count(); ++v) {
            const auto* valueDesc = enumDesc->value(v);
            ustring labelName = toUnicodeString(valueDesc->name());
            int number = valueDesc->number();
            if (number < std::numeric_limits<int16_t>::min() || number > std::numeric_limits<int16_t>::max()) {
                throw std::runtime_error("Enum value '" + valueDesc->name() + "' in " + enumDesc->full_name() +
                                         " is out of range for Roxal enums.");
            }
            Value enumValue = Value::enumVal(static_cast<int16_t>(number), enumObj->enumTypeId);
            enumObj->enumLabelValues[labelName.hashCode()] = std::make_pair(labelName, enumValue);
            if (std::string doc = commentOn(valueDesc); !doc.empty())
                enumObj->memberDocs[labelName.hashCode()] = toUnicodeString(doc);
        }

        m_declByFullName->emplace(enumDesc->full_name(), declVal);
        if (topLevel)
            m_declByShortName->emplace(enumDesc->name(), declVal);
    };

    for (int e = 0; e < file_desc->enum_type_count(); ++e)
        registerEnum(file_desc->enum_type(e), true);

    // A message's type, with the enums and messages declared inside it as its
    // nested types: Outer.Inner, Outer.Kind.KIND_A.  A nested type is known
    // only through its parent, so two messages can each have a Status.
    std::function<Value(const Descriptor*, bool)> registerMessage = [&](const Descriptor* msgDesc, bool topLevel) -> Value {
        // Skip if already registered
        if (auto it = m_declByFullName->find(msgDesc->full_name()); it != m_declByFullName->end())
            return it->second;

        // Before the fields, which look their enums up.
        for (int e = 0; e < msgDesc->enum_type_count(); ++e)
            registerEnum(msgDesc->enum_type(e), false);

        Value declVal = Value::objectTypeVal(toUnicodeString(msgDesc->name()), false);
        ObjObjectType* obj = asObjectType(declVal);
        obj->doc = toUnicodeString(commentOn(msgDesc));
        // Before the nested messages, one of which may have a field of this type.
        m_declByFullName->emplace(msgDesc->full_name(), declVal);

        auto nest = [&](const std::string& name, const Value& type) {
            ObjObjectType::NestedType nestedType;
            nestedType.name = toUnicodeString(name);
            nestedType.type = type;
            obj->nestedTypes[nestedType.name.hashCode()] = nestedType;
        };
        for (int e = 0; e < msgDesc->enum_type_count(); ++e) {
            Value enumDecl = declForFullName(msgDesc->enum_type(e)->full_name());
            if (!enumDecl.isNil())
                nest(msgDesc->enum_type(e)->name(), enumDecl);
        }
        for (int n = 0; n < msgDesc->nested_type_count(); ++n) {
            const Descriptor* nested = msgDesc->nested_type(n);
            if (nested->options().map_entry())
                continue;   // the entry type protoc makes up for a map field
            nest(nested->name(), registerMessage(nested, false));
        }

        for (int f = 0; f < msgDesc->field_count(); f++) {
            const auto* field = msgDesc->field(f);
            ObjObjectType::Property prop;
            prop.name = toUnicodeString(field->name());
            prop.ownerType = declVal.weakRef();

            Value def;
            switch(field->cpp_type()) {
                case FieldDescriptor::CPPTYPE_BOOL:
                    prop.type = Value::typeSpecVal(ValueType::Bool);
                    def = defaultValue(ValueType::Bool);
                    break;
                case FieldDescriptor::CPPTYPE_DOUBLE:
                case FieldDescriptor::CPPTYPE_FLOAT:
                    prop.type = Value::typeSpecVal(ValueType::Real);
                    def = defaultValue(ValueType::Real);
                    break;
                case FieldDescriptor::CPPTYPE_UINT32:
                case FieldDescriptor::CPPTYPE_UINT64:
                case FieldDescriptor::CPPTYPE_INT32:
                case FieldDescriptor::CPPTYPE_INT64:
                case FieldDescriptor::CPPTYPE_ENUM:
                {
                    if (field->cpp_type() == FieldDescriptor::CPPTYPE_ENUM) {
                        Value enumDecl = declForFullName(field->enum_type()->full_name());
                        if (!enumDecl.isNil() && isEnumType(enumDecl)) {
                            prop.type = enumDecl;
                            const EnumValueDescriptor* defaultDesc = field->default_value_enum();
                            int defaultNumber = defaultDesc ? defaultDesc->number() : 0;
                            def = enumValueFromNumber(field->enum_type(), defaultNumber);
                        } else {
                            prop.type = Value::typeSpecVal(ValueType::Enum);
                            def = defaultValue(ValueType::Int);
                        }
                    } else {
                        prop.type = Value::typeSpecVal(ValueType::Int);
                        def = defaultValue(ValueType::Int);
                    }
                    break;
                }
                case FieldDescriptor::CPPTYPE_MESSAGE:
                    prop.type = Value::nilVal();
                    def = defaultValue(ValueType::Nil);
                    break;
                case FieldDescriptor::CPPTYPE_STRING:
                    prop.type = Value::typeSpecVal(ValueType::String);
                    def = defaultValue(ValueType::String);
                    break;
                default:
                    prop.type = Value::nilVal();
                    def = defaultValue(ValueType::Nil);
                    break;
            }

            if (field->is_map()) {
                prop.type = Value::typeSpecVal(ValueType::Dict);
                def = Value::dictVal();
            }
            else if (field->is_repeated()) {
                prop.type = Value::typeSpecVal(ValueType::List);
                def = Value::listVal();
            }
            else if (field->has_presence()) {
                // Unset is distinct from set to the default: nil is unset.
                prop.acceptsNil = true;
                def = Value::nilVal();
            }

            prop.initialValue = def;

            auto hash = prop.name.hashCode();
            obj->properties.emplace(hash, prop);
            obj->propertyOrder.push_back(hash);
            if (std::string doc = commentOn(field); !doc.empty())
                obj->memberDocs[hash] = toUnicodeString(doc);
        }

        if (topLevel)
            m_declByShortName->emplace(msgDesc->name(), declVal);
        return declVal;
    };

    for (int i = 0; i < file_desc->message_type_count(); i++)
        registerMessage(file_desc->message_type(i), true);

    // Now that all the types are there, give the message fields theirs: a
    // message can have a field of its own type, or of one declared after it.
    std::function<void(const Descriptor*)> typeMessageFields = [&](const Descriptor* msgDesc) {
        ObjObjectType* obj = asObjectType(declForFullName(msgDesc->full_name()));
        for (int f = 0; f < msgDesc->field_count(); ++f) {
            const auto* field = msgDesc->field(f);
            if (field->cpp_type() == FieldDescriptor::CPPTYPE_MESSAGE && !field->is_repeated())
                obj->properties.at(toUnicodeString(field->name()).hashCode()).type =
                    declForFullName(field->message_type()->full_name());
        }
        for (int n = 0; n < msgDesc->nested_type_count(); ++n)
            if (!msgDesc->nested_type(n)->options().map_entry())
                typeMessageFields(msgDesc->nested_type(n));
    };
    for (int i = 0; i < file_desc->message_type_count(); i++)
        typeMessageFields(file_desc->message_type(i));
}


std::vector<ProtoAdapter::ServiceInfo> ProtoAdapter::addServices(const std::string& protoFile)
{
    std::lock_guard<std::recursive_mutex> lk(m_mutex);

    std::vector<ServiceInfo> services;
    const std::string importName = importNameFor(protoFile);
    if (importName.empty())
        return services;

    auto* file_desc = m_pool->FindFileByName(importName);

    if (!file_desc) {
        logError("Unable to import proto file: " + protoFile);
        return services;
    }

    m_lastPackage = file_desc->package();

    if (!m_filesWithServices.insert(file_desc->name()).second)
        return services;

    for (int i = 0; i < file_desc->service_count(); i++) {
        auto* service = file_desc->service(i);
        m_serviceList.push_back(service);
        ServiceInfo info;
        info.name = service->name();
        info.package = file_desc->package();
        std::string path;
        if (!m_sourceTree.VirtualFileToDiskFile(importName, &path))
            path = importName;
        auto sourceOf = [&](const auto* declaration) {
            ServiceInfo::Source source { path, 0, commentOn(declaration) };
            google::protobuf::SourceLocation location;
            if (declaration->GetSourceLocation(&location))
                source.line = location.start_line + 1;
            return source;
        };
        info.source = sourceOf(service);
        for (int j = 0; j < service->method_count(); j++) {
            auto* methodDesc = service->method(j);
            ServiceInfo::Method m;
            m.name = methodDesc->name();
            m.source = sourceOf(methodDesc);
            m.inputTypeFullName = methodDesc->input_type()->full_name();
            m.outputTypeFullName = methodDesc->output_type()->full_name();
            auto fieldTypes = [](const Descriptor* message) {
                std::vector<std::string> names;
                for (int f = 0; f < message->field_count(); ++f) {
                    const auto* field = message->field(f);
                    if (field->is_repeated())   // a map field is too
                        names.push_back("");
                    else if (field->message_type())
                        names.push_back(field->message_type()->full_name());
                    else
                        names.push_back(field->enum_type() ? field->enum_type()->full_name() : "");
                }
                return names;
            };
            m.inputFieldTypes = fieldTypes(methodDesc->input_type());
            m.outputFieldTypes = fieldTypes(methodDesc->output_type());
            m.clientStreaming = methodDesc->client_streaming();
            m.serverStreaming = methodDesc->server_streaming();
            info.methods.push_back(std::move(m));
        }
        services.push_back(std::move(info));
    }

    return services;
}


std::string ProtoAdapter::generateProtocRequest(const std::string& methodName, const Value& arg)
{
    std::string message = getMessageNameFromMethod(methodName, true);
    std::lock_guard<std::recursive_mutex> lk(m_mutex);
    auto* desc = m_pool->FindMessageTypeByName(message);
    if (!desc)
        throw std::runtime_error("generateProtocRequest() - unknown request type for " + methodName);

    std::unique_ptr<Message> msg(m_dynfactory->GetPrototype(desc)->New());
    if (!isObjectInstance(arg))
        throw std::runtime_error("generateProtocRequest() - expected arg to be request message instance of type "+message);
    ObjectInstance* instance = asObjectInstance(arg);
    generateProtocSubRequest(msg.get(), instance);

    if (!msg->IsInitialized())   // proto2 only
        throw std::invalid_argument("Required field(s) not set: " + msg->InitializationErrorString());

    std::string serialized;
    if(!msg->SerializeToString(&serialized))
        throw std::runtime_error("generateProtocRequest() - Unable to serialize message");

    return serialized;
}


void ProtoAdapter::generateProtocSubRequest(Message* msg, ObjectInstance* instance)
{
    auto* desc = msg->GetDescriptor();
    auto* refl = msg->GetReflection();

    for (int i = 0; i < desc->field_count(); i++) {
        auto* field = desc->field(i);
        int32_t hash = toUnicodeString(field->name()).hashCode();
        auto it = instance->findProperty(hash);
        Value v = it ? it->value : Value::nilVal();

        if (field->is_map())
            setMapField(msg, field, v);
        else if (field->is_repeated())
            setRepeatedField(msg, field, v);
        else if (field->has_presence() && v.isNil())
            continue;   // not set
        else {
            // Setting a second member of a oneof would silently unset the first.
            if (const auto* oneof = field->real_containing_oneof(); oneof && refl->HasOneof(*msg, oneof))
                throw std::invalid_argument("Only one of '" + refl->GetOneofFieldDescriptor(*msg, oneof)->name()
                                            + "' and '" + field->name() + "' can be set (oneof "
                                            + oneof->name() + " of " + desc->name() + ")");
            setFieldValue(msg, field, v, /*add=*/false);
        }
    }
}

void ProtoAdapter::setFieldValue(Message* msg, const FieldDescriptor* field, const Value& v, bool add)
{
    auto* refl = msg->GetReflection();
    switch(field->cpp_type())
    {
        case FieldDescriptor::CPPTYPE_BOOL:
            add ? refl->AddBool(msg, field, v.asBool()) : refl->SetBool(msg, field, v.asBool());
            break;

        case FieldDescriptor::CPPTYPE_DOUBLE:
            add ? refl->AddDouble(msg, field, v.asReal()) : refl->SetDouble(msg, field, v.asReal());
            break;

        case FieldDescriptor::CPPTYPE_ENUM: {
            int enumValue = v.isEnum() ? static_cast<int>(v.asEnum()) : v.asInt();
            add ? refl->AddEnumValue(msg, field, enumValue) : refl->SetEnumValue(msg, field, enumValue);
            break;
        }

        case FieldDescriptor::CPPTYPE_FLOAT:
            add ? refl->AddFloat(msg, field, v.asReal()) : refl->SetFloat(msg, field, v.asReal());
            break;

        case FieldDescriptor::CPPTYPE_INT32:
            add ? refl->AddInt32(msg, field, v.asInt()) : refl->SetInt32(msg, field, v.asInt());
            break;

        case FieldDescriptor::CPPTYPE_INT64:
            add ? refl->AddInt64(msg, field, v.asInt()) : refl->SetInt64(msg, field, v.asInt());
            break;

        case FieldDescriptor::CPPTYPE_UINT32:
            add ? refl->AddUInt32(msg, field, v.asInt()) : refl->SetUInt32(msg, field, v.asInt());
            break;

        case FieldDescriptor::CPPTYPE_UINT64:
            add ? refl->AddUInt64(msg, field, v.asInt()) : refl->SetUInt64(msg, field, v.asInt());
            break;

        case FieldDescriptor::CPPTYPE_STRING: {
            if (v.isNil() && !add)
                break;   // a string can be nil: left unset
            if (!isString(v))
                throw std::invalid_argument("Expected string for field " + field->name());
            std::string text = toUTF8StdString(asStringObj(v)->s);
            add ? refl->AddString(msg, field, text) : refl->SetString(msg, field, text);
            break;
        }

        case FieldDescriptor::CPPTYPE_MESSAGE:
        {
            if (v.isNil())
                break;
            if (!isObjectInstance(v))
                throw std::invalid_argument("Expected object instance for message field "+field->name());
            Message* innerMsg = add ? refl->AddMessage(msg, field) : refl->MutableMessage(msg, field);
            generateProtocSubRequest(innerMsg, asObjectInstance(v));
        }
        break;

        default:
            throw std::runtime_error("Unsupported data type for field " + field->name());
    }
}

void ProtoAdapter::setRepeatedField(Message* msg, const FieldDescriptor* field, const Value& v)
{
    if (!isList(v))
        throw std::invalid_argument("Expected list for repeated field " + field->name());
    for (const auto& element : asList(v)->getElements())
        setFieldValue(msg, field, element, /*add=*/true);
}

void ProtoAdapter::setMapField(Message* msg, const FieldDescriptor* field, const Value& v)
{
    if (!isDict(v))
        throw std::invalid_argument("Expected dict for map field " + field->name());
    // On the wire, and to reflection, a map is a repeated field of messages
    // with a key and a value.
    const FieldDescriptor* keyField = field->message_type()->map_key();
    const FieldDescriptor* valueField = field->message_type()->map_value();
    for (const auto& [key, value] : asDict(v)->items()) {
        if (key.isNil() || value.isNil())
            throw std::invalid_argument("A map can't hold nil: field " + field->name());
        Message* entry = msg->GetReflection()->AddMessage(msg, field);
        try {
            setFieldValue(entry, keyField, key, /*add=*/false);
            setFieldValue(entry, valueField, value, /*add=*/false);
        } catch (const std::invalid_argument& e) {
            // The entry's own fields are just "key" and "value".
            throw std::invalid_argument("In map field " + field->name() + ": " + e.what());
        }
    }
}


Value ProtoAdapter::generateRoxalResponse(const std::string& methodName, const std::string& response)
{
    std::string message = getMessageNameFromMethod(methodName, false);
    std::lock_guard<std::recursive_mutex> lk(m_mutex);
    auto* desc = m_pool->FindMessageTypeByName(message);
    if (!desc) {
        logError("Could not find response descriptor for " + methodName);
        return Value::nilVal();
    }

    std::unique_ptr<Message> msg(m_dynfactory->GetPrototype(desc)->New());

    if(!msg->ParseFromArray(response.data(), static_cast<int>(response.size()))) {
        VM::emitDiagnostic("Could not parse response for method " + methodName,
                           OutputSeverity::Error, "grpc.response");
        return Value::nilVal();
    }

    Value declVal = declForFullName(desc->full_name());
    if (declVal.isNil()) {
        // No Roxal declaration for this message type.  Happens when a streamed
        // response arrives during shutdown, after clearDecls() has torn down the
        // declaration maps.  Log and drop rather than throw: this runs on a
        // background stream-reader thread where an uncaught exception would
        // std::terminate the process.
        logError("No declaration for message type " + desc->full_name());
        return Value::nilVal();
    }

    Value instanceVal = Value::objectInstanceVal(declVal);
    ObjectInstance* instance = asObjectInstance(instanceVal);

    generateSubResponse(*msg, instance);
    return instanceVal;
}


void ProtoAdapter::generateSubResponse(const Message& msg, ObjectInstance* instance)
{
    auto* desc = msg.GetDescriptor();
    auto* refl = msg.GetReflection();

    for (int i = 0; i < desc->field_count(); i++) {
        auto* field = desc->field(i);
        int32_t hash = toUnicodeString(field->name()).hashCode();
        auto& slot = instance->propertySlot(hash);

        if (field->is_map())
            slot.assign(mapFieldValue(msg, field));
        else if (field->is_repeated()) {
            Value list = Value::listVal();
            for (int n = 0; n < refl->FieldSize(msg, field); n++)
                asList(list)->append(fieldValue(msg, field, n));
            slot.assign(list);
        }
        // A field that the sender didn't set is nil, as it is in a message
        // built here, if the protocol can tell.  So the member of a oneof that
        // is set is the one that isn't nil.
        else if (field->has_presence() && !refl->HasField(msg, field))
            slot.assign(Value::nilVal());
        else
            slot.assign(fieldValue(msg, field));
    }
}


Value ProtoAdapter::fieldValue(const Message& msg, const FieldDescriptor* field, int index)
{
    auto* refl = msg.GetReflection();

    switch (field->cpp_type())
    {
        case FieldDescriptor::CPPTYPE_INT32:
            return Value::intVal(index < 0 ? refl->GetInt32(msg, field) : refl->GetRepeatedInt32(msg, field, index));

        case FieldDescriptor::CPPTYPE_INT64:
            return Value::intVal(index < 0 ? refl->GetInt64(msg, field) : refl->GetRepeatedInt64(msg, field, index));

        case FieldDescriptor::CPPTYPE_UINT32:
            return Value::intVal(static_cast<int64_t>(
                index < 0 ? refl->GetUInt32(msg, field) : refl->GetRepeatedUInt32(msg, field, index)));

        case FieldDescriptor::CPPTYPE_UINT64:
            return Value::intVal(static_cast<int64_t>(
                index < 0 ? refl->GetUInt64(msg, field) : refl->GetRepeatedUInt64(msg, field, index)));

        case FieldDescriptor::CPPTYPE_DOUBLE:
            return Value::realVal(index < 0 ? refl->GetDouble(msg, field) : refl->GetRepeatedDouble(msg, field, index));

        case FieldDescriptor::CPPTYPE_FLOAT:
            return Value::realVal(index < 0 ? refl->GetFloat(msg, field) : refl->GetRepeatedFloat(msg, field, index));

        case FieldDescriptor::CPPTYPE_BOOL:
            return Value::boolVal(index < 0 ? refl->GetBool(msg, field) : refl->GetRepeatedBool(msg, field, index));

        case FieldDescriptor::CPPTYPE_ENUM:
            return enumValueFromNumber(field->enum_type(),
                index < 0 ? refl->GetEnumValue(msg, field) : refl->GetRepeatedEnumValue(msg, field, index));

        case FieldDescriptor::CPPTYPE_STRING:
            return Value::stringVal(toUnicodeString(
                index < 0 ? refl->GetString(msg, field) : refl->GetRepeatedString(msg, field, index)));

        case FieldDescriptor::CPPTYPE_MESSAGE:
        {
            Value declVal = declForFullName(field->message_type()->full_name());
            if (declVal.isNil()) {
                VM::emitDiagnostic(
                    "DEBUG: declForFullName returned nil for: " +
                        field->message_type()->full_name(),
                    OutputSeverity::Debug, "grpc.response");
                return Value::nilVal();
            }
            Value instVal = Value::objectInstanceVal(declVal);
            generateSubResponse(index < 0 ? refl->GetMessage(msg, field) : refl->GetRepeatedMessage(msg, field, index),
                                asObjectInstance(instVal));
            return instVal;
        }

        default:
            VM::emitDiagnostic("Undefined message type for field " + field->name(),
                               OutputSeverity::Error, "grpc.response");
            return Value::nilVal();
    }
}

Value ProtoAdapter::mapFieldValue(const Message& msg, const FieldDescriptor* field)
{
    auto* refl = msg.GetReflection();
    const FieldDescriptor* keyField = field->message_type()->map_key();
    const FieldDescriptor* valueField = field->message_type()->map_value();

    // A map has no order, and protobuf's varies from run to run.
    std::vector<const Message*> entries;
    for (int i = 0; i < refl->FieldSize(msg, field); i++)
        entries.push_back(&refl->GetRepeatedMessage(msg, field, i));
    std::sort(entries.begin(), entries.end(), [&](const Message* a, const Message* b) {
        auto* r = a->GetReflection();
        switch (keyField->cpp_type()) {
            case FieldDescriptor::CPPTYPE_STRING: return r->GetString(*a, keyField) < r->GetString(*b, keyField);
            case FieldDescriptor::CPPTYPE_BOOL:   return r->GetBool(*a, keyField) < r->GetBool(*b, keyField);
            case FieldDescriptor::CPPTYPE_INT32:  return r->GetInt32(*a, keyField) < r->GetInt32(*b, keyField);
            case FieldDescriptor::CPPTYPE_INT64:  return r->GetInt64(*a, keyField) < r->GetInt64(*b, keyField);
            case FieldDescriptor::CPPTYPE_UINT32: return r->GetUInt32(*a, keyField) < r->GetUInt32(*b, keyField);
            case FieldDescriptor::CPPTYPE_UINT64: return r->GetUInt64(*a, keyField) < r->GetUInt64(*b, keyField);
            default:                              return false;   // not a key type
        }
    });

    Value dict = Value::dictVal();
    for (const Message* entry : entries)
        asDict(dict)->store(fieldValue(*entry, keyField), fieldValue(*entry, valueField));
    return dict;
}

ObjObjectType* ProtoAdapter::enumTypeFromDescriptor(const EnumDescriptor* enumDesc) const
{
    if (!enumDesc)
        return nullptr;

    Value declVal = declForFullName(enumDesc->full_name());
    if (declVal.isNil() || !isEnumType(declVal))
        return nullptr;

    return asObjectType(declVal);
}

Value ProtoAdapter::enumValueFromNumber(const EnumDescriptor* enumDesc, int number) const
{
    if (!enumDesc)
        return Value::intVal(number);

    ObjObjectType* enumType = enumTypeFromDescriptor(enumDesc);
    if (!enumType)
        return Value::intVal(number);

    if (number < std::numeric_limits<int16_t>::min() ||
        number > std::numeric_limits<int16_t>::max()) {
        throw std::runtime_error(
            "Enum value out of range when constructing '" + enumDesc->full_name() + "'");
    }

    return Value::enumVal(static_cast<int16_t>(number), enumType->enumTypeId);
}


bool ProtoAdapter::nameMatch(const std::string& fullName, const std::string& name) const
{
    if (fullName == name)
        return true;
    auto pos = fullName.find_last_of('.');
    if (pos != std::string::npos) {
        std::string shortName = fullName.substr(pos + 1);
        return shortName == name;
    }
    return false;
}

Value ProtoAdapter::declForFullName(const std::string& fullName) const
{
    // Guarded for the same reason as clearDecls(): a server-streaming
    // reader thread decodes responses through here, concurrently with
    // whatever the main thread is doing to the decl maps.
    std::lock_guard<std::recursive_mutex> lk(m_mutex);
    auto it = m_declByFullName->find(fullName);
    if (it != m_declByFullName->end())
        return it->second;
    auto pos = fullName.find_last_of('.');
    if (pos != std::string::npos) {
        std::string shortName = fullName.substr(pos + 1);
        auto sit = m_declByShortName->find(shortName);
        if (sit != m_declByShortName->end())
            return sit->second;
    }
    return Value::nilVal();
}


std::string ProtoAdapter::nameInPackage(const std::string& fullName) const
{
    std::lock_guard<std::recursive_mutex> lk(m_mutex);
    const FileDescriptor* file = nullptr;
    if (const auto* message = m_pool->FindMessageTypeByName(fullName))
        file = message->file();
    else if (const auto* enumeration = m_pool->FindEnumTypeByName(fullName))
        file = enumeration->file();
    return file && !file->package().empty() ? fullName.substr(file->package().size() + 1) : fullName;
}


void ProtoAdapter::logError(const std::string& errormsg) const
{
    VM::emitDiagnostic(errormsg, OutputSeverity::Error, "grpc");
}

void ProtoAdapter::clearDecls()
{
    // MUST hold m_mutex.  generateRoxalResponse() takes the lock for the
    // whole of a response decode, and that decode reaches the decl maps
    // via declForFullName().  Server-streaming calls run that decode on a
    // reader thread, so clearing the maps unguarded races a live decode
    // and corrupts the hashtable mid-lookup -- seen as a SIGSEGV in
    // _M_find_before_node when a client with an open stream exits.
    std::lock_guard<std::recursive_mutex> lk(m_mutex);
    m_declByFullName->clear();
    m_declByShortName->clear();
    m_filesWithServices.clear();
    m_filesWithTypes.clear();
}

#endif // ROXAL_ENABLE_GRPC
