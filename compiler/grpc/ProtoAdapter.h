#pragma once

#ifdef ROXAL_ENABLE_GRPC

#include <google/protobuf/descriptor.h>
#include <google/protobuf/descriptor.pb.h>
#include <google/protobuf/compiler/importer.h>
#include <google/protobuf/descriptor_database.h>
#include <google/protobuf/dynamic_message.h>
#include <google/protobuf/message.h>

#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <memory>
#include <mutex>

#include "Value.h"
#include "Object.h"
#include "GCRoots.h"

class ErrorPrinter;

namespace roxal {

    class ProtoAdapter
    {
    public:
        explicit ProtoAdapter(const std::string& proto_path);
        ~ProtoAdapter();

        std::string getFullMethodName(const std::string& methodName) const;
        std::string getFullMessageName(const std::string& messageName) const;
        std::string getFormattedMethodName(const std::string& methodName) const;
        std::string getMessageNameFromMethod(const std::string& methodName, bool isRequest);

            struct ServiceInfo {
                // Where the .proto declares it, and the comment there.
                struct Source {
                    std::string file;
                    int line = 0;
                    std::string doc;
                };
                struct Method {
                    std::string name;
                    Source source;
                    std::string inputTypeFullName;
                    std::string outputTypeFullName;
                    // The full name of the message or enum type of each field,
                    // empty for a field of a builtin type (so also for a
                    // repeated or map field).
                    std::vector<std::string> inputFieldTypes;
                    std::vector<std::string> outputFieldTypes;
                    bool clientStreaming = false;
                    bool serverStreaming = false;
                };
                std::string name;
                std::string package;
                Source source;
                std::vector<Method> methods;
            };

            // The services of protoFile, once: a file imported again (by a host
            // and then by a program, say) has none, so its service types stay
            // the ones already in its module.
            std::vector<ServiceInfo> addServices(const std::string& protoFile);

        // The types at the top level of a proto file, and those of the files it
        // imports, directly or not.
        struct FileTypes {
            std::vector<Value> own;
            std::vector<Value> imported;   // the nearest files' first
        };
        FileTypes allocateObjects(const std::string& protoFile);
        std::string packageName() const { return m_lastPackage; }
        Value declForFullName(const std::string& fullName) const;
        // A message or enum type's name without its package, such as
        // Outer.Inner: what it is called in its package's module.
        std::string nameInPackage(const std::string& fullName) const;

        std::string generateProtocRequest(const std::string& methodName, const Value& arg);
        void generateProtocSubRequest(google::protobuf::Message* msg, ObjectInstance* instance);
        // Encode `v` as a value of `field`: the field's only one, or with `add`
        // another element of a repeated field.
        void setFieldValue(google::protobuf::Message* msg, const google::protobuf::FieldDescriptor* field, const Value& v, bool add);
        void setRepeatedField(google::protobuf::Message* msg, const google::protobuf::FieldDescriptor* field, const Value& v);
        void setMapField(google::protobuf::Message* msg, const google::protobuf::FieldDescriptor* field, const Value& v);

        Value generateRoxalResponse(const std::string& methodName, const std::string& response);
        void generateSubResponse(const google::protobuf::Message& msg, ObjectInstance* instance);
        // The value of `field`, or of the element at `index` of a repeated one.
        Value fieldValue(const google::protobuf::Message& msg, const google::protobuf::FieldDescriptor* field, int index = -1);
        Value mapFieldValue(const google::protobuf::Message& msg, const google::protobuf::FieldDescriptor* field);

        void addProtoSearchPath(const std::string& path);
        bool nameMatch(const std::string& fullName, const std::string& name) const;

        // The decl maps are typed GC roots (TracedMember, v2 phase B) --
        // self-registered for the adapter's lifetime.
        // Release retained Values while the VM object graph is still alive
        // (module unloading, before the shutdown sweep).
        void clearDecls();

    private:
        // Make the types of a file, after those of the files it imports.  Once
        // for each file.
        void registerTypes(const google::protobuf::FileDescriptor* file_desc);
        ObjObjectType* enumTypeFromDescriptor(const google::protobuf::EnumDescriptor* enumDesc) const;
        Value enumValueFromNumber(const google::protobuf::EnumDescriptor* enumDesc, int number) const;

        google::protobuf::compiler::DiskSourceTree m_sourceTree;
        std::unique_ptr<ErrorPrinter> m_errorPrinter;
        // Proto files are read through m_sourceTree, as with protobuf's Importer.
        // A file it doesn't have falls back to m_wellKnownTypes: protobuf's own
        // google/protobuf/*.proto, which few proto folders ship.
        std::unique_ptr<google::protobuf::SimpleDescriptorDatabase> m_wellKnownTypes;
        std::unique_ptr<google::protobuf::compiler::SourceTreeDescriptorDatabase> m_database;
        std::unique_ptr<google::protobuf::DescriptorPool> m_pool;
        std::unique_ptr<google::protobuf::DynamicMessageFactory> m_dynfactory;
        std::vector<const google::protobuf::ServiceDescriptor*> m_serviceList;
        std::unordered_set<std::string> m_filesWithServices;   // the files addServices() has done
        std::unordered_set<std::string> m_filesWithTypes;      // the files registerTypes() has done
        TracedMember<std::unordered_map<std::string, Value>> m_declByFullName;
        TracedMember<std::unordered_map<std::string, Value>> m_declByShortName;
        std::vector<std::string> m_searchPaths;   // canonical, in the order m_sourceTree searches them
        std::string m_lastPackage;
        mutable std::recursive_mutex m_mutex;

        std::string canonicalPath(const std::string& path) const;
        // The name to import a proto file under; empty, with the error logged,
        // when the file can't be imported. Call with m_mutex held.
        std::string importNameFor(const std::string& protoFile);
        void logError(const std::string& errormsg) const;
    };
}

#endif // ROXAL_ENABLE_GRPC
