#include <compiler/OverloadResolver.h>

#include <compiler/Object.h>
#include <core/AST.h>

#include <algorithm>
#include <sstream>


namespace roxal {


using type::BuiltinType;
using FuncType = type::Type::FuncType;
using ParamType = type::Type::FuncType::ParamType;
using ObjectType = type::Type::ObjectType;


// Per-argument compatibility result. The numeric value IS the rank used
// in scoring (lower = better). Two tiers of implicit conversion:
//  - StrictImplicitConv (rank 2) — safe widening (byte→int, int→real, etc.)
//    that is allowed in BOTH strict and non-strict contexts.
//  - NonStrictImplicitConv (rank 4) — lossy / surprising conversions
//    (e.g. string→int, real→int) that are only allowed in non-strict
//    context and are ranked below untyped so a wildcard catches them
//    rather than silently coercing.
enum class ArgRank : uint8_t {
    Exact                    = 0,
    Subtype                  = 1,
    StrictImplicitConv       = 2,
    Untyped                  = 3,
    NonStrictImplicitConv    = 4,
    UserDefinedImplicitConv  = 5,  // implicit operator T() / implicit init(S)
    ObjectToString           = 6,  // an object with no such operator, rendered
    VariadicAbsorb           = 7,
    Incompatible             = 255
};


// How an argument suits a parameter.
struct ArgMatch {
    ArgRank  rank      = ArgRank::Incompatible;
    uint32_t distance  = 0;      // Subtype: steps up from the argument's type
    // The types known don't settle it.  `rank` and `distance` are then the
    // best it could turn out to be.
    bool     uncertain = false;
};

static bool isObjectOrActor(BuiltinType t)
{
    return t == BuiltinType::Object || t == BuiltinType::Actor;
}

static bool isQualified(const ustring& typeName)
{
    return typeName.indexOf(u'.') >= 0;
}

static ustring lastComponent(const ustring& typeName)
{
    return typeName.tempSubString(typeName.lastIndexOf(u'.') + 1);
}

static ustring conversionOperatorTo(const ustring& typeName)
{
    return ustring("operator->") + lastComponent(typeName);
}

static ustring conversionOperatorTo(BuiltinType t)
{
    return ustring("operator->") + toUnicodeString(type::to_string(t));
}


// ---- Compile time: from what the type::Types describe ----------------------

// Answers about a type that may be known only in part.
enum class Known { No, Yes, Unknown };

static Known either(Known a, Known b)
{
    if (a == Known::Yes || b == Known::Yes) return Known::Yes;
    if (a == Known::Unknown || b == Known::Unknown) return Known::Unknown;
    return Known::No;
}

// Whether `t` is, extends or implements the type named `name`, and in how many
// steps.
static Known isOrDescendsFrom(const type::Type& t, const ustring& name, uint32_t& distance)
{
    if (t.obj.has_value()) {
        const ustring& own = t.obj->name;
        if (own == name) {
            distance = 0;
            return Known::Yes;
        }
        // `mod.T` and `T` may be one type or two
        if ((isQualified(own) || isQualified(name)) && lastComponent(own) == lastComponent(name))
            return Known::Unknown;
    }

    const ObjectType* details = t.objectDetails();
    if (!details)
        return Known::Unknown;

    Known result = Known::No;
    auto consider = [&](const ptr<type::Type>& parent) {
        uint32_t d = 0;
        Known k = parent ? isOrDescendsFrom(*parent, name, d) : Known::Unknown;
        if (k == Known::Yes && (result != Known::Yes || d + 1 < distance))
            distance = d + 1;
        result = either(result, k);
    };
    if (details->extends.has_value())
        consider(details->extends.value());
    for (const auto& iface : details->implements)
        consider(iface);
    return result;
}

// Whether `t` has, or inherits, the implicit conversion operator `name`.
static Known hasImplicitOperator(const type::Type& t, const ustring& name)
{
    const ObjectType* details = t.objectDetails();
    if (!details)
        return Known::Unknown;
    for (const auto& method : details->methods)
        if (method.name == name)
            return ast::hasModifier(method.methodModifiers, ast::MethodModifier::Implicit)
                       ? Known::Yes : Known::No;
    if (!details->extends.has_value())
        return Known::No;
    return details->extends.value() ? hasImplicitOperator(*details->extends.value(), name)
                                    : Known::Unknown;
}

static ArgMatch matchType(const type::Type& param, const type::Type& arg,
                          bool strictMode, bool userConversions);

// Whether `target` has an implicit init taking an `arg`.
static Known hasImplicitInitFrom(const type::Type& target, const type::Type& arg)
{
    if (target.declaration && target.declaration->builtin == BuiltinType::Enum)
        return Known::No;
    const ObjectType* details = target.objectDetails();
    if (!details)
        return Known::Unknown;
    bool declaresInit = false;
    Known result = Known::No;
    for (const auto& method : details->methods) {
        if (method.name != ustring("init"))
            continue;
        declaresInit = true;
        if (!ast::hasModifier(method.methodModifiers, ast::MethodModifier::Implicit)
            || !method.funcType || method.funcType->params.size() != 1)
            continue;
        const auto& p = method.funcType->params[0];
        if (!p.has_value() || !p->type.has_value() || !p->type.value())
            return Known::Yes;   // takes anything
        ArgMatch m = matchType(*p->type.value(), arg, /*strictMode=*/true, /*userConversions=*/false);
        if (m.rank != ArgRank::Incompatible)
            result = either(result, m.uncertain ? Known::Unknown : Known::Yes);
    }
    // a type's own inits hide its parent's
    if (declaresInit || !details->extends.has_value())
        return result;
    return details->extends.value() ? hasImplicitInitFrom(*details->extends.value(), arg)
                                    : Known::Unknown;
}

static ArgMatch matchType(const type::Type& param, const type::Type& arg,
                          bool strictMode, bool userConversions)
{
    auto certain = [](ArgRank rank, uint32_t distance = 0) { return ArgMatch{ rank, distance, false }; };
    auto atBest  = [](ArgRank rank, uint32_t distance = 0) { return ArgMatch{ rank, distance, true }; };
    auto byUserConversion = [&](Known k) {
        if (!userConversions || k == Known::No)
            return certain(ArgRank::Incompatible);
        return k == Known::Yes ? certain(ArgRank::UserDefinedImplicitConv)
                               : atBest(ArgRank::UserDefinedImplicitConv);
    };

    const bool argIsObject = isObjectOrActor(arg.builtin);

    if (isObjectOrActor(param.builtin)) {   // any named type, including an enum
        if (!param.obj.has_value())
            return atBest(ArgRank::Exact);
        const ustring& name = param.obj->name;

        if (argIsObject) {
            if (!arg.obj.has_value())
                return atBest(ArgRank::Exact);
            uint32_t distance = 0;
            switch (isOrDescendsFrom(arg, name, distance)) {
                case Known::Yes:
                    return certain(distance == 0 ? ArgRank::Exact : ArgRank::Subtype, distance);
                case Known::Unknown:
                    return isQualified(name) ? atBest(ArgRank::Exact) : atBest(ArgRank::Subtype, 1);
                case Known::No:
                    break;
            }
            return byUserConversion(either(hasImplicitOperator(arg, conversionOperatorTo(name)),
                                           hasImplicitInitFrom(param, arg)));
        }
        if (arg.builtin == BuiltinType::Enum) {
            if (!arg.enumer.has_value())
                return atBest(ArgRank::Exact);
            if (arg.enumer->name == name)
                return certain(ArgRank::Exact);
            if (isQualified(name) && arg.enumer->name == lastComponent(name))
                return atBest(ArgRank::Exact);
        }
        else if (type::convertibleTo(arg.builtin, param.builtin, /*strict=*/true))   // nil
            return certain(ArgRank::StrictImplicitConv);
        return byUserConversion(hasImplicitInitFrom(param, arg));
    }

    if (param.builtin == arg.builtin)
        return certain(ArgRank::Exact);

    if (argIsObject) {
        Known hasOperator = hasImplicitOperator(arg, conversionOperatorTo(param.builtin));
        if (userConversions && hasOperator != Known::No)
            return byUserConversion(hasOperator);
        if (userConversions && param.builtin == BuiltinType::String)
            return certain(ArgRank::ObjectToString);
        if (!strictMode && (param.builtin == BuiltinType::Dict || param.builtin == BuiltinType::Range))
            return certain(ArgRank::NonStrictImplicitConv);
        return certain(ArgRank::Incompatible);
    }

    if (type::convertibleTo(arg.builtin, param.builtin, /*strict=*/true))
        return certain(ArgRank::StrictImplicitConv);
    if (!strictMode && type::convertibleTo(arg.builtin, param.builtin, /*strict=*/false))
        return certain(ArgRank::NonStrictImplicitConv);
    return certain(ArgRank::Incompatible);
}


// ---- Run time: from the actual types ---------------------------------------

// The type of an object, actor or enum value; null for any other value.
static ObjObjectType* declaredTypeOf(const Value& v)
{
    if (v.isEnum()) {
        auto it = ObjObjectType::enumTypes.find(v.enumTypeId());
        return it == ObjObjectType::enumTypes.end() ? nullptr : it->second;
    }
    if (isObjectInstance(v))
        return asObjectType(asObjectInstance(v)->instanceType);
    if (isActorInstance(v))
        return asObjectType(asActorInstance(v)->instanceType);
    return nullptr;
}

static ObjObjectType* asNamedType(const Value& v)
{
    return (isObjectType(v) || isEnumType(v)) ? static_cast<ObjObjectType*>(v.asObj()) : nullptr;
}

// The type that `name` (`T`, `mod.T` or `Outer.T`) has in the module where
// `function` is declared; null when it isn't a name of that module.
static ObjObjectType* resolveTypeName(ObjFunction* function, const ustring& name)
{
    Value found = function ? function->moduleType.strongRef() : Value::nilVal();
    int32_t start = 0;
    while (start <= name.length()) {
        int32_t dot = name.indexOf(ustring("."), start);
        int32_t end = dot < 0 ? name.length() : dot;
        ustring part(name.tempSubString(start, end - start));
        if (isModuleType(found)) {
            auto var = asModuleType(found)->vars.load(part);
            if (!var.has_value())
                return nullptr;
            found = var.value();
        }
        else if (auto* outer = asNamedType(found)) {
            auto it = outer->nestedTypes.find(part.hashCode());
            if (it == outer->nestedTypes.end())
                return nullptr;
            found = it->second.type;
        }
        else
            return nullptr;
        start = end + 1;
    }
    return asNamedType(found);
}

// The fewest steps from `t` up to a type satisfying `isTarget`, or -1.
template<typename Pred>
static int64_t stepsUpTo(ObjObjectType* t, const Pred& isTarget)
{
    if (isTarget(t))
        return 0;
    int64_t best = -1;
    auto consider = [&](const Value& parent) {
        if (!isObjectType(parent))
            return;
        int64_t d = stepsUpTo(asObjectType(parent), isTarget);
        if (d >= 0 && (best < 0 || d + 1 < best))
            best = d + 1;
    };
    consider(t->superType);
    for (const Value& iface : t->implementedInterfaces)
        consider(iface);
    return best;
}

// The overloads of method `name` that calls on a `t` see: those of the nearest
// type up the chain that declares any.
static const std::vector<ObjObjectType::Method>* visibleOverloads(ObjObjectType* t, const ustring& name)
{
    const int32_t hash = name.hashCode();
    while (t) {
        auto it = t->methods.find(hash);
        if (it != t->methods.end() && !it->second.overloads.empty())
            return &it->second.overloads;
        t = isObjectType(t->superType) ? asObjectType(t->superType) : nullptr;
    }
    return nullptr;
}

static bool hasImplicitOperator(ObjObjectType* t, const ustring& name)
{
    auto* overloads = visibleOverloads(t, name);
    if (!overloads || !isClosure(overloads->front().closure))
        return false;
    return ast::hasModifier(asFunction(asClosure(overloads->front().closure)->function)->methodModifiers,
                            ast::MethodModifier::Implicit);
}

static ArgMatch matchValue(const type::Type& param, ObjFunction* function, const Value& arg,
                           bool strictMode, bool userConversions);

static bool hasImplicitInitFrom(ObjObjectType* target, const Value& arg)
{
    auto* overloads = visibleOverloads(target, ustring("init"));
    if (!overloads)
        return false;
    for (const auto& method : *overloads) {
        if (!isClosure(method.closure))
            continue;
        ObjFunction* init = asFunction(asClosure(method.closure)->function);
        if (init->arity != 1
            || !ast::hasModifier(init->methodModifiers, ast::MethodModifier::Implicit))
            continue;
        if (!init->funcType.has_value() || !init->funcType.value()->func.has_value())
            return true;
        const auto& params = init->funcType.value()->func->params;
        if (params.empty() || !params[0].has_value() || !params[0]->type.has_value() || !params[0]->type.value())
            return true;   // takes anything
        if (matchValue(*params[0]->type.value(), init, arg, /*strictMode=*/true,
                       /*userConversions=*/false).rank != ArgRank::Incompatible)
            return true;
    }
    return false;
}

// `function` is the one declaring the parameter, in whose module its type is
// named.
static ArgMatch matchValue(const type::Type& param, ObjFunction* function, const Value& arg,
                           bool strictMode, bool userConversions)
{
    ptr<type::Type> argType = valueRuntimeType(arg);
    if (!argType)
        return ArgMatch{ ArgRank::Exact };   // a kind of value not ranked

    ObjObjectType* actual = declaredTypeOf(arg);

    if (isObjectOrActor(param.builtin)) {    // any named type, including an enum
        if (!param.obj.has_value())
            return ArgMatch{ isObjectOrActor(argType->builtin) ? ArgRank::Exact : ArgRank::Incompatible };
        const ustring& name = param.obj->name;
        ObjObjectType* target = resolveTypeName(function, name);

        if (actual) {
            int64_t steps = target ? stepsUpTo(actual, [&](ObjObjectType* t) { return t == target; }) : -1;
            if (steps < 0) {
                // By name, for a type that isn't a name of the module (it is
                // local to a function), or that a remote actor has its own
                // copy of.
                const ustring last = lastComponent(name);
                steps = stepsUpTo(actual, [&](ObjObjectType* t) { return t->name == last; });
                if (steps >= 0 && target)
                    steps += 1000;   // the type itself is better
            }
            if (steps >= 0)
                return ArgMatch{ steps == 0 ? ArgRank::Exact : ArgRank::Subtype, uint32_t(steps) };
        }
        else if (type::convertibleTo(argType->builtin, param.builtin, /*strict=*/true))   // nil
            return ArgMatch{ ArgRank::StrictImplicitConv };

        bool converts = userConversions
            && ((actual && !arg.isEnum() && hasImplicitOperator(actual, conversionOperatorTo(name)))
                || (target && !target->isEnumeration && hasImplicitInitFrom(target, arg)));
        return ArgMatch{ converts ? ArgRank::UserDefinedImplicitConv : ArgRank::Incompatible };
    }

    // The builtin conversions don't depend on more than the argument's builtin
    // type, except that an object has only the operators its type declares.
    if (actual && !arg.isEnum() && userConversions
        && hasImplicitOperator(actual, conversionOperatorTo(param.builtin)))
        return ArgMatch{ ArgRank::UserDefinedImplicitConv };
    if (actual && !arg.isEnum())
        argType->obj->complete = true;   // ... and that has been looked at
    return matchType(param, *argType, strictMode, userConversions);
}


static ArgMatch matchArg(const ParamType& param, const OverloadResolver::Candidate& candidate,
                         const OverloadResolver::ArgInfo& arg, bool strictMode)
{
    // Param has no declared type → wildcard.
    if (!param.type.has_value() || !param.type.value())
        return ArgMatch{ ArgRank::Untyped };

    if (arg.value.has_value()) {
        ObjFunction* function = isClosure(candidate.target)
                                    ? asFunction(asClosure(candidate.target)->function) : nullptr;
        return matchValue(*param.type.value(), function, arg.value.value(), strictMode,
                          /*userConversions=*/true);
    }

    // Unknown arg type at compile time → optimistically rank as exact match.
    // resolve() tracks unknowns, and turns a tentative ResolvedUnique into
    // NeedsRuntime when an unknown could have flipped the decision.
    if (!arg.type)
        return ArgMatch{ ArgRank::Exact };

    return matchType(*param.type.value(), *arg.type, strictMode, /*userConversions=*/true);
}


OverloadResolver::Score
OverloadResolver::scoreOne(const Candidate&            cand,
                           const std::vector<ArgInfo>& args,
                           bool                        strictMode)
{
    Score s;

    if (!cand.funcType || !cand.funcType->func.has_value()) {
        return s;  // not a callable — infeasible
    }
    auto& fn = cand.funcType->func.value();
    auto& params = fn.params;

    // Determine required vs defaulted regular param counts; identify variadic.
    int regularCount = 0;
    int requiredCount = 0;
    bool hasVariadic = false;
    int variadicAt = -1;

    for (size_t i = 0; i < params.size(); ++i) {
        if (!params[i].has_value()) {
            // unnamed param slot — treat as a regular required positional.
            ++regularCount;
            ++requiredCount;
            continue;
        }
        auto& p = params[i].value();
        if (p.variadic) {
            hasVariadic = true;
            variadicAt = static_cast<int>(i);
            break;  // variadic must be last
        }
        ++regularCount;
        if (!p.hasDefault)
            ++requiredCount;
    }

    int argCount = static_cast<int>(args.size());

    // Arity feasibility.
    if (hasVariadic) {
        if (argCount < requiredCount)
            return s;
    } else {
        if (argCount < requiredCount || argCount > regularCount)
            return s;
    }

    s.feasible = true;

    // Per-arg ranking.
    for (int i = 0; i < argCount; ++i) {
        bool absorbed = hasVariadic && i >= variadicAt;
        ArgMatch match;

        if (absorbed) {
            // The variadic param's element type, if any, can apply per-element.
            // For now treat absorption as a sticky variadic match without
            // discriminating element types. (Refine later if needed.)
            match.rank = ArgRank::VariadicAbsorb;
        } else if (static_cast<size_t>(i) >= params.size() || !params[i].has_value()) {
            // Position with no param slot (shouldn't happen given arity check).
            match.rank = ArgRank::Incompatible;
        } else {
            match = matchArg(params[i].value(), cand, args[i], strictMode);
        }

        if (match.rank == ArgRank::Incompatible) {
            s.feasible = false;
            return s;
        }
        s.totalRank += static_cast<uint32_t>(match.rank);
        s.subtypeDistance += match.distance;
        s.uncertain = s.uncertain || match.uncertain;
    }

    // Count params satisfied by their default value (params past argCount
    // that have a default). Used as a tie-breaker so a candidate with
    // matching arity beats one that fills the gap with defaults.
    if (!hasVariadic) {
        for (int i = argCount; i < (int)params.size(); ++i) {
            if (params[i].has_value() && params[i]->hasDefault)
                ++s.defaultsActivated;
        }
    }

    return s;
}


bool OverloadResolver::isBetter(const Score& a, const Score& b)
{
    if (a.feasible != b.feasible)
        return a.feasible && !b.feasible;
    if (a.totalRank != b.totalRank)
        return a.totalRank < b.totalRank;
    if (a.subtypeDistance != b.subtypeDistance)
        return a.subtypeDistance < b.subtypeDistance;
    if (a.defaultsActivated != b.defaultsActivated)
        return a.defaultsActivated < b.defaultsActivated;
    return false;  // tied
}


OverloadResolver::ResolveResult
OverloadResolver::resolve(const std::vector<Candidate>& candidates,
                          const std::vector<ArgInfo>&   args,
                          bool                          staticDispatchAttempt,
                          bool                          strictMode)
{
    ResolveResult r;

    if (candidates.empty()) {
        r.kind = ResolveResult::NoMatch;
        return r;
    }

    bool anyUnknownArg = false;
    if (staticDispatchAttempt) {
        for (auto& a : args) {
            if (!a.type && !a.value.has_value()) { anyUnknownArg = true; break; }
        }
    }

    std::vector<Score> scores;
    scores.reserve(candidates.size());
    for (auto& c : candidates)
        scores.push_back(scoreOne(c, args, strictMode));

    // Find best feasible.
    int bestIdx = -1;
    for (size_t i = 0; i < scores.size(); ++i) {
        if (!scores[i].feasible) continue;
        if (bestIdx < 0 || isBetter(scores[i], scores[bestIdx]))
            bestIdx = static_cast<int>(i);
    }

    if (bestIdx < 0) {
        r.kind = ResolveResult::NoMatch;
        return r;
    }

    // Count ties at the best score.
    std::vector<uint16_t> tied;
    for (size_t i = 0; i < scores.size(); ++i) {
        if (!scores[i].feasible) continue;
        if (static_cast<int>(i) == bestIdx) { tied.push_back(static_cast<uint16_t>(i)); continue; }
        if (!isBetter(scores[bestIdx], scores[i]))
            tied.push_back(static_cast<uint16_t>(i));  // not strictly worse → tied
    }

    // An uncertain score is the best the candidate could do.  So a certain one
    // that beats every other is the choice, whatever the uncertain turn out to
    // be, and otherwise the choice waits for the actual types.
    bool uncertainTie = false;
    for (auto idx : tied)
        uncertainTie = uncertainTie || scores[idx].uncertain;
    size_t feasibleCount = std::count_if(scores.begin(), scores.end(),
                                         [](const Score& s) { return s.feasible; });
    if (staticDispatchAttempt && uncertainTie && feasibleCount > 1) {
        r.kind = ResolveResult::NeedsRuntime;
        r.chosenIndex = static_cast<uint16_t>(bestIdx);
        r.tiedIndices = std::move(tied);
        return r;
    }

    if (tied.size() > 1) {
        // Multiple equally-good candidates.
        if (staticDispatchAttempt && anyUnknownArg) {
            r.kind = ResolveResult::NeedsRuntime;
            r.tiedIndices = std::move(tied);
            return r;
        }
        r.kind = ResolveResult::Ambiguous;
        r.tiedIndices = std::move(tied);
        return r;
    }

    // Unique best at compile time, but unknown args might have flipped any
    // feasible candidate from worse to tied. Conservatively defer to runtime.
    if (staticDispatchAttempt && anyUnknownArg) {
        // Check: is there any other feasible candidate that an unknown arg
        // could plausibly promote to a tie? For now, if any other feasible
        // candidate exists, defer.
        if (feasibleCount > 1) {
            r.kind = ResolveResult::NeedsRuntime;
            r.chosenIndex = static_cast<uint16_t>(bestIdx);
            return r;
        }
    }

    r.kind = ResolveResult::ResolvedUnique;
    r.chosenIndex = static_cast<uint16_t>(bestIdx);
    return r;
}


std::string OverloadResolver::ambiguityDiagnostic(
    const ustring&     callName,
    const std::vector<Candidate>& candidates,
    const std::vector<uint16_t>&  tied,
    const std::vector<ArgInfo>&   args)
{
    std::ostringstream os;
    std::string name;
    callName.toUTF8String(name);
    os << "Ambiguous call to '" << name << "' — ";
    os << tied.size() << " overloads match equally well:\n";
    for (auto idx : tied) {
        if (idx < candidates.size() && candidates[idx].funcType) {
            os << "  " << candidates[idx].funcType->toString() << "\n";
        }
    }
    return os.str();
}


std::string OverloadResolver::noMatchDiagnostic(
    const ustring&     callName,
    const std::vector<Candidate>& candidates,
    const std::vector<ArgInfo>&   args)
{
    std::ostringstream os;
    std::string name;
    callName.toUTF8String(name);
    os << "No matching overload for call to '" << name << "' (" << args.size() << " args).\n";
    os << "Candidates:\n";
    for (auto& c : candidates) {
        if (c.funcType) os << "  " << c.funcType->toString() << "\n";
    }
    return os.str();
}


ptr<type::Type> valueRuntimeType(const Value& v)
{
    // Minimal: an object, actor or enum value gives only its type's name.
    // matchValue() looks at the actual type for the rest.
    if (v.isNil()) {
        auto t = make_ptr<type::Type>();
        t->builtin = type::BuiltinType::Nil;
        return t;
    }
    if (v.isBool())  { auto t = make_ptr<type::Type>(); t->builtin = type::BuiltinType::Bool;  return t; }
    if (v.isByte())  { auto t = make_ptr<type::Type>(); t->builtin = type::BuiltinType::Byte;  return t; }
    if (v.isInt())   { auto t = make_ptr<type::Type>(); t->builtin = type::BuiltinType::Int;   return t; }
    if (v.isReal())  { auto t = make_ptr<type::Type>(); t->builtin = type::BuiltinType::Real;  return t; }
    if (v.isEnum()) {
        auto t = make_ptr<type::Type>(type::BuiltinType::Enum);
        t->enumer = type::Type::EnumType{};
        if (auto* enumType = declaredTypeOf(v))
            t->enumer->name = enumType->name;
        return t;
    }

    if (!v.isObj())
        return nullptr;

    auto* obj = v.asObj();
    switch (obj->type) {
        case ObjType::String:  { auto t = make_ptr<type::Type>(); t->builtin = type::BuiltinType::String; return t; }
        case ObjType::Range:   { auto t = make_ptr<type::Type>(); t->builtin = type::BuiltinType::Range;  return t; }
        case ObjType::List:    { auto t = make_ptr<type::Type>(); t->builtin = type::BuiltinType::List;   return t; }
        case ObjType::Dict:    { auto t = make_ptr<type::Type>(); t->builtin = type::BuiltinType::Dict;   return t; }
        case ObjType::Vector:  { auto t = make_ptr<type::Type>(); t->builtin = type::BuiltinType::Vector; return t; }
        case ObjType::Matrix:  { auto t = make_ptr<type::Type>(); t->builtin = type::BuiltinType::Matrix; return t; }
        case ObjType::Tensor:  { auto t = make_ptr<type::Type>(); t->builtin = type::BuiltinType::Tensor; return t; }
        case ObjType::Orient:  { auto t = make_ptr<type::Type>(); t->builtin = type::BuiltinType::Orient; return t; }
        case ObjType::Signal:  { auto t = make_ptr<type::Type>(); t->builtin = type::BuiltinType::Signal; return t; }
        case ObjType::Instance: {
            auto t = make_ptr<type::Type>();
            auto* inst = static_cast<ObjectInstance*>(obj);
            t->builtin = type::BuiltinType::Object;
            ObjectType ot;
            if (inst && inst->instanceType.isObj()) {
                auto* ity = static_cast<ObjObjectType*>(inst->instanceType.asObj());
                if (ity) ot.name = ity->name;
            }
            t->obj = ot;
            return t;
        }
        case ObjType::Actor: {
            auto t = make_ptr<type::Type>();
            auto* inst = static_cast<ActorInstance*>(obj);
            t->builtin = type::BuiltinType::Actor;
            ObjectType ot;
            if (inst && inst->instanceType.isObj()) {
                auto* ity = static_cast<ObjObjectType*>(inst->instanceType.asObj());
                if (ity) ot.name = ity->name;
            }
            t->obj = ot;
            return t;
        }
        default:
            return nullptr;
    }
}


// Compare a single param type for invariant equality, used by the
// override-compatibility check. Both sides must be either both untyped
// (no declared type) or both typed with the same builtin and (for
// object/actor types) the same ObjectType name.
static bool paramTypeEqualsForOverride(const std::optional<ParamType>& a,
                                       const std::optional<ParamType>& b)
{
    if (a.has_value() != b.has_value()) return false;
    if (!a.has_value()) return true;
    auto& at = a->type;
    auto& bt = b->type;
    if (at.has_value() != bt.has_value()) return false;
    if (!at.has_value()) return true;  // both untyped — match
    if (!at.value() || !bt.value()) return false;
    if (at.value()->builtin != bt.value()->builtin) return false;
    bool isObj = (at.value()->builtin == BuiltinType::Object ||
                  at.value()->builtin == BuiltinType::Actor);
    if (isObj) {
        if (at.value()->obj.has_value() != bt.value()->obj.has_value()) return false;
        if (at.value()->obj.has_value() &&
            at.value()->obj.value().name != bt.value()->obj.value().name) return false;
    }
    if (a->variadic != b->variadic) return false;
    return true;
}


// Return type covariance: concrete's return type must be the same as or
// a subtype of abstract's. Builtin equality is required. For object/actor
// types, the compile-time type::Type::ObjectType doesn't reliably carry
// the extends/implements chain at the FuncType level (those fields are
// populated on the TypeDecl's own type::Type but not always on a FuncType's
// referenced return type). To avoid false rejections, we admit any
// object→object pairing and let the runtime type-assignment check at the
// actual call site enforce subtype safety. Same pattern as user-defined
// implicit conversion admission elsewhere in the resolver.
static bool returnTypeCovariant(const std::vector<ptr<type::Type>>& abs,
                                const std::vector<ptr<type::Type>>& con)
{
    if (abs.empty() && con.empty()) return true;
    if (abs.size() != con.size()) return false;
    for (size_t i = 0; i < abs.size(); ++i) {
        auto& a = abs[i];
        auto& c = con[i];
        if (!a || !c) return false;
        if (a->builtin != c->builtin) return false;
        if (a->builtin == BuiltinType::Object || a->builtin == BuiltinType::Actor) {
            // Both are object/actor; admit permissively and rely on the
            // runtime call-site type assignment to enforce subtype safety.
            // (The compile-time type::Type may not have obj.has_value() or
            // a populated extends chain on a FuncType return type ref.)
            continue;
        }
        // Otherwise builtin equality already verified.
    }
    return true;
}


bool OverloadResolver::signatureCompatibleForOverride(const ptr<type::Type>& abstract,
                                                      const ptr<type::Type>& concrete)
{
    if (!abstract || !concrete) return false;
    if (!abstract->func.has_value() || !concrete->func.has_value()) return false;
    auto& af = abstract->func.value();
    auto& cf = concrete->func.value();
    if (af.params.size() != cf.params.size()) return false;
    for (size_t i = 0; i < af.params.size(); ++i) {
        if (!paramTypeEqualsForOverride(af.params[i], cf.params[i]))
            return false;
    }
    return returnTypeCovariant(af.returnTypes, cf.returnTypes);
}


std::string OverloadResolver::signatureToString(const ustring& name,
                                                const ptr<type::Type>&    funcType)
{
    std::ostringstream os;
    std::string n; name.toUTF8String(n);
    os << n << "(";
    if (funcType && funcType->func.has_value()) {
        auto& fn = funcType->func.value();
        for (size_t i = 0; i < fn.params.size(); ++i) {
            if (i) os << ", ";
            const auto& p = fn.params[i];
            if (!p.has_value()) { os << "?"; continue; }
            std::string pn; p->name.toUTF8String(pn);
            os << pn;
            if (p->variadic) os << "...";
            if (p->type.has_value() && p->type.value()) {
                os << " :" << type::to_string(p->type.value()->builtin);
            }
        }
    }
    os << ")";
    return os.str();
}


}  // namespace roxal
