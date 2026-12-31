#pragma once
#include "slang/ast/Compilation.h"
#include "slang/ast/EvalContext.h"
#include "slang/ast/TimingControl.h"
#include "slang/ast/expressions/AssignmentExpressions.h"
#include "slang/ast/expressions/CallExpression.h"
#include "slang/ast/expressions/ConversionExpression.h"
#include "slang/ast/expressions/LiteralExpressions.h"
#include "slang/ast/expressions/MiscExpressions.h"
#include "slang/ast/expressions/OperatorExpressions.h"
#include "slang/ast/expressions/SelectExpressions.h"
#include "slang/ast/statements/ConditionalStatements.h"
#include "slang/ast/statements/LoopStatements.h"
#include "slang/ast/statements/MiscStatements.h"
#include "slang/ast/symbols/BlockSymbols.h"
#include "slang/ast/symbols/ClassSymbols.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/CoverSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/MemberSymbols.h"
#include "slang/ast/symbols/ParameterSymbols.h"
#include "slang/ast/symbols/PortSymbols.h"
#include "slang/ast/symbols/SubroutineSymbols.h"
#include "slang/ast/types/AllTypes.h"
#include "slang/text/SourceManager.h"
#include "svvm/model.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace wolvrix::svvm::runtime {
using namespace slang;
using namespace slang::ast;
using V = ConstantValue;
using E = Expression;
using K = ExpressionKind;
using S = StatementKind;
using Slots = std::unordered_map<const Symbol*, V>;
inline V num(int64_t n) {
    return SVInt(32, uint64_t(n), true);
}
inline V id(uint64_t n) {
    return SVInt(64, n, false);
}
inline V flag(bool n) {
    return SVInt(1, n, false);
}
inline int64_t integer(const V& v) {
    if (v.isNullHandle()) return 0;
    if (!v.isInteger()) throw std::runtime_error("expected integer, got " + v.toString());
    if (v.integer().hasUnknown()) throw std::runtime_error("unknown integer");
    return int64_t(
        *v.integer().extend(std::max(64u, v.integer().getBitWidth()), v.integer().isSigned()).getRawPtr());
}
inline std::string str(const V& v) {
    if (v.isString()) return v.str();
    if (v.isInteger()) return v.convertToStr().str();
    return v.toString();
}
struct Object {
    const ClassType* type = nullptr;
    Slots fields;
    int64_t capacity = 0;
    std::unordered_set<std::string_view> disabledConstraints;
    std::deque<V> messages;
    std::unique_ptr<std::mt19937> rng;
};
struct Frame {
    uint64_t self = 0;
    Slots slots;
    std::unordered_map<const Symbol*, V*> refs;
    std::shared_ptr<Frame> outer;
    const SubroutineSymbol* method = nullptr;
    const Scope* scope = nullptr;
    SourceLocation site;
    V result;
    V lhs;
};
using Env = std::shared_ptr<Frame>;
struct ProcessContext;
struct Process {
    size_t pid;
    size_t parent;
    bool done = false;
    bool killed = false;
    bool queued = false;
    bool pendingAssertion = false;
    Env assertionSample, previousSample;
    uint64_t event = 0;
    std::function<bool()> condition;
    std::function<void()> body;
    std::unique_ptr<ProcessContext> context;
    std::exception_ptr failure;
    std::vector<std::string> trace;
    SourceLocation location;
    Process(size_t pid, size_t parent, std::function<void()> body);
    ~Process();
    void resume();
};
struct Finish {};
struct Stop {};
struct Return {};
struct Break {};
struct Continue {};
struct BoundModel {
    struct PendingOutput {
        V latest;
        size_t count = 0;
        bool continuous = false;
    };
    const Model* api = nullptr;
    std::string path;
    const ModelDebug* debug = nullptr;
    std::shared_ptr<void> instance;
    std::vector<const E*> ports;
    decltype(ModelV2::eval4) eval4 = nullptr;
    std::vector<uint64_t> values;
    std::vector<uint64_t> masks;
    std::vector<size_t> wordOffsets;
    std::vector<bool> fourState;
    std::vector<PendingOutput> pendingOutputs;
    size_t evaluations = 0;
    struct InitialEdge {
        size_t port;
        EdgeKind edge;
        V before;
    };
    std::vector<InitialEdge> initialEdges;
    bool resample = false;
};
struct ClockSignal {
    const ClockVarSymbol* symbol;
    const SignalEventControl* trigger;
    V previous;
    uint64_t inputDelay, outputDelay;
    std::optional<uint64_t> lastEdge;
    std::optional<V> pending;
    std::deque<std::pair<uint64_t, V>> history;
};
struct Coverage {
    const CovergroupType* type;
    Env env;
    bool enabled = true;
    uint64_t samples = 0;
    std::map<const Symbol*, std::vector<uint64_t>> hits;
    std::unordered_map<const Symbol*, int64_t> weights;
    struct Range {
        int64_t lo, hi;
    };
    std::unordered_map<const CoverpointSymbol*, std::vector<Range>> partitions;
};
struct Runtime {
    std::unordered_map<uint32_t, std::shared_ptr<std::FILE>> files;
    uint32_t nextFile = 0x80000003u;
    std::unordered_set<V*> randDisabled;
    std::unordered_map<V*, std::unordered_set<uint64_t>> randCycles;
    std::deque<Coverage> groups;
    void reportCoverage(bool writeFile);
    V constructCoverage(const E& expr, Env frame);
    V coverageCall(const CallExpression& call, Env frame);
    std::unordered_map<V*, ClockSignal> clocks;
    using Updates = std::vector<std::function<void()>>;
    std::map<uint64_t, Updates> drives;
    Updates observed;
    Env sampled;
    void snapshot();
    std::unordered_map<const ClockingBlockSymbol*, uint64_t> clockEvents;
    void bindClock(const ClockingBlockSymbol& block);
    void sampleClocks();
    void driveClock(ClockSignal& signal, V value);
    static bool edge(EdgeKind kind, const V& oldValue, const V& value);
    SourceManager& sources;
    Compilation& compilation;
    std::vector<std::string> args;
    std::vector<std::shared_ptr<void>> libraries;
    std::unordered_map<std::string, ModelV2> models;
    std::unordered_map<std::string, RandomizeInitialX> modelInitializers;
    std::unordered_map<std::string, ModelHdl> modelHdl;
    std::unordered_map<std::string, ModelXmr> modelXmr;
    struct Xmr {
        std::string module;
        size_t index;
        BoundModel* model = nullptr;
    };
    std::unordered_map<const ValueSymbol*, Xmr> xmrs;
    V accessXmr(const ValueSymbol& sym, SourceLocation loc, const V* write = nullptr);
    std::unordered_map<std::string, const ModelDebug*> modelDebug;
    std::string debugDir = ".";
    std::string vcdPath = "dump.vcd";
    std::ofstream vcd;
    std::vector<BoundModel*> traced;
    std::vector<BoundModel*> vcdModels;
    std::vector<std::string> vcdPrevious;
    void openDebug();
    void dumpDebug();
    void finishDebug();
    void selectDump(const CallExpression& call, Env frame);
    std::deque<BoundModel> bound;
    std::vector<const InstanceSymbol*> interfaces{nullptr};
    std::unordered_map<const Symbol*, uint64_t> interfaceIds;
    std::unordered_map<const Symbol*, const E*> aliases;
    Env root = std::make_shared<Frame>();
    struct Connection {
        std::string name;
        const Type* type;
        bool output;
        const E* expr;
    };
    std::vector<Connection> connections(const InstanceSymbol& instance);
    std::unordered_set<const InstanceSymbol*> dutInstances;
    void selectDuts(const std::vector<std::string>& paths, const char* plan, bool checkPlan);
    void bindTestbench(const InstanceSymbol& instance);
    void bindModel(const InstanceSymbol& instance);
    void bindInterface(const InstanceSymbol& instance);
    bool zeroUnknownInputs = false;
    std::unordered_set<const E*> coercedInputs;
    std::vector<const AssignmentExpression*> continuous;
    size_t continuousOutputBits = 0;
    void settle();
    bool settleModels();
    V* interfaceMember(const E& receiver, const Symbol& member, Env f);
    size_t nextArg = 0;
    void loadLibrary(const char* path);
    V dpi(const CallExpression& call, Env frame);
    bool replay = false;
    std::deque<uint64_t> solutions;
    std::mt19937 random{1};
    std::optional<uint64_t> initSeed;
    bool randomizeInitialX = false;
    std::deque<Object> heap{1};
    Slots globals;
    std::unordered_set<const Symbol*> initialized;
    std::deque<Process> processes;
    std::deque<size_t> ready;
    std::deque<size_t> inactive;
    std::map<uint64_t, std::vector<size_t>> timers;
    std::vector<std::function<void()>> nba;
    std::vector<const Statement*> finals;
    Process* current = nullptr;
    struct TimeFormat {
        int units, digits;
        std::string suffix;
        int width;
    };
    std::optional<TimeFormat> timeFormat;
    uint64_t precisionFs = 1;
    TimeScale timeScale(Env f) const;
    uint64_t ticks(const V& value, TimeScale scale, SourceLocation loc) const;
    double localTime(Env f) const;
    uint64_t maxSteps = 50000000;
    uint64_t now = 0, steps = 0, nextEvent = 1;
    bool verbose = std::getenv("SVVM_TRACE");
    Runtime(SourceManager& sm, Compilation& c) : sources(sm), compilation(c) {}
    ~Runtime();
    std::string site(SourceLocation loc) const;
    [[noreturn]] void fail(SourceLocation loc, const std::string& what) const;
    void tick(SourceLocation loc);
    void run();
    void startup();
    void enqueue(size_t pid);
    size_t spawn(std::function<void()> body);
    void suspend();
    void wait(std::function<bool()> condition);
    void kill(size_t pid);
    void delay(uint64_t dt);
    void trigger(uint64_t event);
    void exec(const Statement& stmt, Env frame);
    void timing(const TimingControl& time, Env frame);
    V eval(const E& expr, Env frame);
    V* ref(const E& expr, Env frame, bool create = true);
    void store(const E& expr, Env frame, V value);
    V& slot(const ValueSymbol& symbol, Env frame);
    V initial(const Type& type);
    void randomizeInitial(const VariableSymbol& var);
    void randomizeResidualX();
    void randomizeInitialModels();
    void initStatic(const VariableSymbol& var);
    V invoke(const CallExpression& call, Env frame, uint64_t receiver = 0);
    V builtin(const CallExpression& call, Env frame);
    V randomize(const CallExpression& call, Env frame);
    double weight(const Constraint& constraint, Env frame, SourceLocation loc);
    bool inside(const V& value, const E& choice, Env frame);
    logic_t matchInside(const V& value, const E& choice, Env frame);
    std::mt19937& generator(uint64_t receiver);
    V construct(const NewClassExpression& expr, Env frame);
    void constructBase(const ClassType& cls, uint64_t obj, const CallExpression* call, Env frame);
    std::string format(const CallExpression& call, size_t first, Env frame);
};
} // namespace wolvrix::svvm::runtime
