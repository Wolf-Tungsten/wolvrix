#include "runtime.hpp"
#include "slang/syntax/AllSyntax.h"

#include <dlfcn.h>

namespace wolvrix::svvm::runtime {
void Runtime::loadLibrary(const char* path) {
    void* lib = dlopen(std::string_view(path) == "@self" ? nullptr : path, RTLD_NOW | RTLD_LOCAL);
    if (!lib) throw std::runtime_error(dlerror());
    libraries.emplace_back(lib, dlclose);
    auto getV2 = reinterpret_cast<const ModelV2* (*)()>(dlsym(lib, "svvm_model_v2"));
    auto getV1 = reinterpret_cast<const Model* (*)()>(dlsym(lib, "svvm_model_v1"));
    if (!getV2 && !getV1) return;
    auto* v2 = getV2 ? getV2() : nullptr;
    auto* model = getV2 ? (v2 ? &v2->base : nullptr) : getV1();
    if (!model || !model->module || !model->create || !model->destroy || !model->ports ||
        (v2 ? !v2->eval4 : !model->eval) ||
        !models.emplace(model->module, ModelV2{*model, v2 ? v2->eval4 : nullptr}).second)
        throw std::runtime_error("invalid or duplicate model in " + std::string(path));
    if (auto hdl = reinterpret_cast<ModelHdl>(dlsym(lib, "svvm_model_hdl_v1")))
        modelHdl.emplace(model->module, hdl);
    if (auto xmr = reinterpret_cast<ModelXmr>(dlsym(lib, "svvm_model_xmr_v1")))
        modelXmr.emplace(model->module, xmr);
    if (auto getDebug = reinterpret_cast<const ModelDebug* (*)()>(dlsym(lib, "svvm_model_debug_v1"))) {
        auto* debug = getDebug();
        if (!debug || bool(debug->open) != bool(debug->dump))
            throw std::runtime_error("invalid model debug hooks in " + std::string(path));
        modelDebug.emplace(model->module, debug);
    }
    if (v2) {
        auto hook = reinterpret_cast<RandomizeInitialX>(dlsym(lib, "svvm_model_randomize_initial_x"));
        if (hook) modelInitializers.emplace(model->module, hook);
    }
}

// Scalar arguments and results use the same ABI. Packed vectors are
// passed by pointer even for inputs, and cannot use this return path.
extern "C" uint64_t svvm_call_integer_dpi(void* function, const uint64_t* words, size_t count);

static void checkScalar(const Type& type) {
    if (type.isEnum()) return checkScalar(type.getCanonicalType().as<EnumType>().baseType);
    if (type.isVoid() || type.isString() || type.isCHandle() || type.isScalar()) return;
    if (type.getCanonicalType().kind == SymbolKind::PredefinedIntegerType && !type.isFourState() &&
        type.getBitWidth() <= 64) return;
    throw std::runtime_error("unsupported DPI type " + type.toString());
}

static uint8_t logicCode(logic_t bit) {
    if (!bit.isUnknown()) return bit.value;
    return bit.value == logic_t::x.value ? 3 : 2;
}

static logic_t logicDigit(uint8_t code) {
    if (code & 2) return (code & 1) ? logic_t::x : logic_t::z;
    return logic_t(code & 1);
}

static bool vectorArgument(const Type& type) {
    const auto& t = type.getCanonicalType();
    if (t.isEnum()) return vectorArgument(t.as<EnumType>().baseType);
    return t.isPackedArray() || (t.kind == SymbolKind::PredefinedIntegerType &&
           t.as<PredefinedIntegerType>().integerKind == PredefinedIntegerType::Integer);
}

// svBitVecVal has one 32-bit word per chunk. svLogicVecVal has a pair
// {aval,bval}. Slang keeps the unknown plane after all data words and
// uses the opposite data bit for X and Z.
static void packVector(const SVInt& value, bool four, std::span<uint32_t> words) {
    const unsigned width = value.getBitWidth();
    const auto* raw = value.getRawPtr();
    const auto* unknown = value.hasUnknown() ? raw + (width + 63) / 64 : nullptr;
    for (unsigned i = 0; i < width; i += 32) {
        const unsigned shift = i % 64;
        const uint32_t bits = raw[i / 64] >> shift;
        const uint32_t mask = unknown ? unknown[i / 64] >> shift : 0;
        if (four) {
            words[2 * (i / 32)] = bits ^ mask;
            words[2 * (i / 32) + 1] = mask;
        } else words[i / 32] = bits & ~mask;
    }
}

static V unpackVector(const Type& type, std::span<const uint32_t> words) {
    const auto width = type.getBitWidth();
    if (!type.isFourState()) return SVInt(width, std::as_bytes(words), type.isSigned());
    std::vector<logic_t> digits(width);
    bool unknown = false;
    for (unsigned i = 0; i < width; ++i) {
        const unsigned offset = 2 * (i / 32);
        const auto a = (words[offset] >> (i % 32)) & 1;
        const auto b = (words[offset + 1] >> (i % 32)) & 1;
        digits[width - i - 1] = logicDigit(a | (b << 1));
        unknown |= b != 0;
    }
    return SVInt::fromDigits(width, LiteralBase::Binary, type.isSigned(), unknown, digits);
}

static V unpack(const Type& t, uint64_t raw) {
    if (t.isVoid()) return {};
    if (t.isString()) return std::string(raw ? reinterpret_cast<const char*>(raw) : "");
    if (t.isCHandle()) return id(raw);
    if (t.isScalar() && t.isFourState()) {
        SVInt bit(logicDigit(raw));
        bit.setSigned(t.isSigned());
        return bit;
    }
    return SVInt(t.getBitWidth(), raw, t.isSigned());
}

V Runtime::dpi(const CallExpression& call, Env f) {
    auto& sub = *std::get<0>(call.subroutine);
    auto& syntax = sub.getSyntax()->as<syntax::DPIImportSyntax>();
    auto name = std::string(syntax.c_identifier ? syntax.c_identifier.valueText() : sub.name);
    auto loc = call.sourceRange.start();
    auto args = call.arguments();
    // The simulator owns the command line, including the executable name.
    if (name == "uvm_dpi_get_next_arg_c") {
        if (integer(eval(*args[0], f))) nextArg = 0;
        if (nextArg == 0) {
            ++nextArg;
            return std::string("svvm");
        }
        if (nextArg > this->args.size()) return std::string();
        return this->args[nextArg++ - 1];
    }
    if (name == "uvm_dpi_get_tool_name_c") return std::string("SVVM");
    if (name == "uvm_dpi_get_tool_version_c") return std::string("0.1");
    if (name == "uvm_hdl_read" || name == "uvm_hdl_check_path" || name == "uvm_hdl_deposit") {
        auto path = str(eval(*args[0], f));
        if (path.starts_with("$root.")) path.erase(0, 6);
        for (auto& dut : bound) {
            auto it = modelHdl.find(dut.api->module);
            if (it == modelHdl.end()) continue;
            auto access = it->second;
            auto width = access(dut.instance.get(), path.c_str(), nullptr, false);
            if (!width || width > 64) continue;
            if (name == "uvm_hdl_check_path") return num(1);
            auto size = sub.getArguments()[1]->getType().getBitWidth();
            if (width > size) return num(0);
            uint64_t data = 0;
            bool write = name == "uvm_hdl_deposit";
            if (write) {
                auto val = eval(*args[1], f).convertToInt(width, false, true);
                if (val.hasUnknown()) return num(0);
                data = *val.integer().getRawPtr();
            }
            if (!access(dut.instance.get(), path.c_str(), &data, write)) return num(0);
            if (write)
                dut.resample = true;
            else
                store(*args[1], f, SVInt(size, data, false));
            return num(1);
        }
        for (auto& [sym, slotValue] : globals) {
            if ((sym->kind != SymbolKind::Variable && sym->kind != SymbolKind::Net) ||
                sym->getParentScope()->asSymbol().kind != SymbolKind::InstanceBody ||
                !slotValue.isInteger() || sym->getHierarchicalPath() != path)
                continue;
            if (name == "uvm_hdl_check_path") return num(1);
            auto& value = slot(sym->as<ValueSymbol>(), root);
            auto& type = sym->as<ValueSymbol>().getType();
            auto width = sub.getArguments()[1]->getType().getBitWidth();
            if (type.getBitWidth() > width) return num(0);
            if (name == "uvm_hdl_read")
                store(*args[1], f, value.convertToInt(width, false, true));
            else
                value =
                    eval(*args[1], f).convertToInt(type.getBitWidth(), type.isSigned(), type.isFourState());
            return num(1);
        }
        return num(0);
    }
    void* fn = nullptr;
    for (auto& lib : libraries)
        if ((fn = dlsym(lib.get(), name.c_str()))) break;
    if (!fn) fail(loc, "unresolved DPI import " + name + " (supply --sv-lib)");

    struct Arg {
        uint64_t value = 0;
        std::string text;
        std::vector<uint32_t> words;
    };
    auto formals = sub.getArguments();
    std::vector<Arg> slots(args.size());
    constexpr size_t maxRegisterArgs = 8;
    std::vector<uint64_t> words(std::max(maxRegisterArgs, args.size()));
    for (size_t i = 0; i < args.size(); ++i) {
        auto& arg = slots[i];
        auto& t = formals[i]->getType();
        const bool vector = vectorArgument(t);
        if (!vector) checkScalar(t);
        if (vector) arg.words.resize(((t.getBitWidth() + 31) / 32) * (t.isFourState() ? 2 : 1));
        auto dir = formals[i]->direction;
        if (dir != ArgumentDirection::Out) {
            auto* expr = args[i];
            if (dir == ArgumentDirection::InOut && expr->kind == K::Assignment)
                expr = &expr->as<AssignmentExpression>().left();
            V value = eval(*expr, f);
            if (t.isIntegral() && value.isInteger() &&
                (value.integer().getBitWidth() != t.getBitWidth() || (!t.isFourState() && value.hasUnknown())))
                value = value.convertToInt(t.getBitWidth(), t.isSigned(), t.isFourState());
            if (t.isString()) {
                arg.text = str(value);
                arg.value = reinterpret_cast<uintptr_t>(arg.text.c_str());
            } else if (vector) {
                packVector(value.integer(), t.isFourState(), arg.words);
            } else if (t.isScalar() && t.isFourState()) {
                arg.value = logicCode(value.integer()[0]);
            } else
                arg.value = integer(value);
        }
        if (vector) words[i] = reinterpret_cast<uintptr_t>(arg.words.data());
        else if (dir == ArgumentDirection::In) words[i] = arg.value;
        else words[i] = reinterpret_cast<uintptr_t>(&arg.value);
    }
    auto& resultType = sub.getReturnType();
    checkScalar(resultType);
    const uint64_t result = svvm_call_integer_dpi(fn, words.data(), args.size());
    for (size_t i = 0; i < slots.size(); ++i) {
        if (formals[i]->direction == ArgumentDirection::In) continue;
        const auto& type = formals[i]->getType();
        auto* target = args[i];
        if (target->kind == K::Assignment) target = &target->as<AssignmentExpression>().left();
        auto value = vectorArgument(type) ? unpackVector(type, slots[i].words) : unpack(type, slots[i].value);
        const auto& dest = *target->type;
        if (dest.isIntegral() && value.isInteger())
            value = value.convertToInt(dest.getBitWidth(), dest.isSigned(), dest.isFourState());
        store(*target, f, std::move(value));
    }
    return unpack(resultType, result);
}
} // namespace wolvrix::svvm::runtime
