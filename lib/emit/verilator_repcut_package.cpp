#include "emit/verilator_repcut_package.hpp"
#include "grhsim_repcut_unit.hpp"
#include "grhsim_compiler_compat.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <optional>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#if defined(__linux__)
#include <sched.h>
#endif

#include "emit/system_verilog.hpp"
#include "slang/numeric/SVInt.h"
namespace wolvrix::lib::emit
{

    namespace
    {
        bool environmentFlag(std::string_view name)
        {
            const char *value = std::getenv(std::string(name).c_str());
            if (value == nullptr)
            {
                return false;
            }
            const std::string normalized = [&]() {
                std::string text(value);
                std::transform(text.begin(), text.end(), text.begin(),
                               [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
                return text;
            }();
            return normalized == "1" || normalized == "true" || normalized == "yes" || normalized == "on";
        }

        template <typename T>
        std::optional<T> getAttribute(const wolvrix::lib::grh::Operation &op, std::string_view key)
        {
            const auto attr = op.attr(key);
            if (!attr)
            {
                return std::nullopt;
            }
            if (const auto *value = std::get_if<T>(&*attr))
            {
                return *value;
            }
            return std::nullopt;
        }

        std::string graphSymbolRequired(const wolvrix::lib::grh::Graph &graph,
                                        wolvrix::lib::grh::SymbolId symbol,
                                        std::string_view context)
        {
            if (!symbol.valid())
            {
                throw std::runtime_error(std::string(context) + " symbol is invalid");
            }
            const std::string text(graph.symbolText(symbol));
            if (text.empty())
            {
                throw std::runtime_error(std::string(context) + " symbol is empty");
            }
            return text;
        }

        std::string opSymbolRequired(const wolvrix::lib::grh::Graph &graph,
                                     wolvrix::lib::grh::OperationId opId)
        {
            return graphSymbolRequired(graph, graph.operationSymbol(opId), "Operation");
        }

        std::string valueSymbolRequired(const wolvrix::lib::grh::Graph &graph,
                                        wolvrix::lib::grh::ValueId valueId)
        {
            return graphSymbolRequired(graph, graph.valueSymbol(valueId), "Value");
        }

        std::vector<const wolvrix::lib::grh::Graph *> graphsInDesignOrder(
            const wolvrix::lib::grh::Design &design,
            const std::unordered_set<std::string> &symbols)
        {
            std::vector<const wolvrix::lib::grh::Graph *> graphs;
            graphs.reserve(symbols.size());
            for (const auto &graphSymbol : design.graphOrder())
            {
                if (symbols.find(graphSymbol) == symbols.end())
                {
                    continue;
                }
                auto it = design.graphs().find(graphSymbol);
                if (it != design.graphs().end() && it->second)
                {
                    graphs.push_back(it->second.get());
                }
            }
            return graphs;
        }

        std::vector<const wolvrix::lib::grh::Graph *> reachableGraphsFromTops(
            const wolvrix::lib::grh::Design &design,
            std::span<const wolvrix::lib::grh::Graph *const> topGraphs)
        {
            std::unordered_set<std::string> reachableSymbols;
            std::vector<const wolvrix::lib::grh::Graph *> worklist;
            worklist.reserve(topGraphs.size());

            for (const auto *graph : topGraphs)
            {
                if (!graph)
                {
                    continue;
                }
                if (reachableSymbols.insert(graph->symbol()).second)
                {
                    worklist.push_back(graph);
                }
            }

            for (std::size_t i = 0; i < worklist.size(); ++i)
            {
                const auto *graph = worklist[i];
                if (!graph)
                {
                    continue;
                }
                for (const auto opId : graph->operations())
                {
                    const auto kind = graph->opKind(opId);
                    if (kind != wolvrix::lib::grh::OperationKind::kInstance &&
                        kind != wolvrix::lib::grh::OperationKind::kBlackbox)
                    {
                        continue;
                    }
                    const auto moduleName = getAttribute<std::string>(graph->getOperation(opId), "moduleName");
                    if (!moduleName || moduleName->empty())
                    {
                        continue;
                    }
                    const auto *targetGraph = design.findGraph(*moduleName);
                    if (!targetGraph)
                    {
                        continue;
                    }
                    if (reachableSymbols.insert(targetGraph->symbol()).second)
                    {
                        worklist.push_back(targetGraph);
                    }
                }
            }

            return graphsInDesignOrder(design, reachableSymbols);
        }

        struct ManifestPort
        {
            std::string name;
            std::string direction;
            int64_t width = 1;
            bool isSigned = false;
        };

        struct ManifestUnit
        {
            enum class Phase
            {
                Early,
                Normal
            };

            std::string instanceName;
            std::string moduleGraphName;
            std::string moduleName;
            std::string sourceSv;
            std::vector<ManifestPort> ports;
            Phase phase = Phase::Normal;
            // Backend-specific generated model/adapter type. Empty for the
            // Verilator path; populated deterministically for GrhSIM.
            std::string backendModelName;
            std::vector<std::string> trackedInputPorts;
            std::vector<std::string> trackedOutputPorts;
        };

        struct UnitShimInfo
        {
            std::string wrapperModuleName;
            std::string wrapperSourceSv;
            std::string wrapperSvText;
            std::vector<ManifestPort> wrapperPorts;
            std::unordered_map<std::string, std::string> inputPortByGraphName;
            std::unordered_map<std::string, std::string> outputPortByGraphName;
            std::unordered_map<std::string, std::string> inoutPortByGraphName;
        };

        struct DriverDesc
        {
            enum class Kind
            {
                Top,
                Unit,
                Const
            };

            Kind kind = Kind::Top;
            std::string instanceName;
            std::string portName;
            std::string constValue;
            bool effectDerived = false;
            bool stateDerived = false;
        };

        struct SinkDesc
        {
            enum class Kind
            {
                Unit,
                Top
            };

            Kind kind = Kind::Unit;
            std::string instanceName;
            std::string portName;
        };

        struct ManifestEdge
        {
            enum class PublishPhase
            {
                EarlyEffect,
                Final
            };

            std::string signal;
            int64_t width = 1;
            bool isSigned = false;
            std::string kind;
            DriverDesc driver;
            std::vector<SinkDesc> sinks;
            PublishPhase publishPhase = PublishPhase::Final;
        };

        struct EdgeKey
        {
            std::string kind;
            wolvrix::lib::grh::ValueId valueId;

            bool operator==(const EdgeKey &other) const noexcept
            {
                return kind == other.kind && valueId == other.valueId;
            }
        };

        struct EdgeKeyHash
        {
            std::size_t operator()(const EdgeKey &key) const noexcept
            {
                std::size_t seed = std::hash<std::string>{}(key.kind);
                seed ^= wolvrix::lib::grh::ValueIdHash{}(key.valueId) + 0x9e3779b9u + (seed << 6u) + (seed >> 2u);
                return seed;
            }
        };

        struct UnitDriverKey
        {
            std::string instanceName;
            std::string portName;

            bool operator==(const UnitDriverKey &other) const noexcept
            {
                return instanceName == other.instanceName && portName == other.portName;
            }
        };

        struct UnitDriverKeyHash
        {
            std::size_t operator()(const UnitDriverKey &key) const noexcept
            {
                std::size_t seed = std::hash<std::string>{}(key.instanceName);
                seed ^= std::hash<std::string>{}(key.portName) + 0x9e3779b9u + (seed << 6u) + (seed >> 2u);
                return seed;
            }
        };

        struct PackageManifest
        {
            std::string topModule;
            std::vector<ManifestPort> topInputs;
            std::vector<ManifestPort> topOutputs;
            std::vector<ManifestUnit> units;
            std::vector<ManifestEdge> connections;
            std::vector<std::string> serialEvalOrder;
        };

        struct PendingUnitInputs
        {
            std::string instanceName;
            std::vector<std::string> inputNames;
            std::vector<wolvrix::lib::grh::ValueId> operands;
        };

        struct AliasAssign
        {
            wolvrix::lib::grh::ValueId src;
            wolvrix::lib::grh::ValueId dst;
        };

        struct CppSignalDesc
        {
            std::string typeName;
            bool isWide = false;
            std::size_t wordCount = 0;
        };

        std::string sanitizeIdentifier(std::string_view text)
        {
            std::string out;
            out.reserve(text.size() + 1);
            for (const unsigned char ch : text)
            {
                if (std::isalnum(ch) || ch == '_')
                {
                    out.push_back(static_cast<char>(ch));
                }
                else
                {
                    out.push_back('_');
                }
            }
            if (out.empty())
            {
                out = "unnamed";
            }
            if (std::isdigit(static_cast<unsigned char>(out.front())))
            {
                out.insert(out.begin(), '_');
            }
            return out;
        }

        std::string trimCopy(std::string_view text)
        {
            std::size_t begin = 0;
            while (begin < text.size() && std::isspace(static_cast<unsigned char>(text[begin])))
            {
                ++begin;
            }
            std::size_t end = text.size();
            while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])))
            {
                --end;
            }
            return std::string(text.substr(begin, end - begin));
        }

        std::string makeUniqueIdentifier(std::string_view base,
                                         std::unordered_set<std::string> &usedIdentifiers)
        {
            std::string candidate = sanitizeIdentifier(base);
            std::string original = candidate;
            std::size_t suffix = 0;
            while (!usedIdentifiers.insert(candidate).second)
            {
                candidate = original + "_" + std::to_string(++suffix);
            }
            return candidate;
        }

        bool isCppKeyword(std::string_view name)
        {
            static const std::unordered_set<std::string_view> keywords = {
                "alignas", "alignof", "and", "and_eq", "asm", "auto", "bitand", "bitor",
                "bool", "break", "case", "catch", "char", "char8_t", "char16_t", "char32_t",
                "class", "compl", "concept", "const", "consteval", "constexpr", "constinit",
                "const_cast", "continue", "co_await", "co_return", "co_yield", "decltype",
                "default", "delete", "do", "double", "dynamic_cast", "else", "enum", "explicit",
                "export", "extern", "false", "float", "for", "friend", "goto", "if", "inline",
                "int", "long", "mutable", "namespace", "new", "noexcept", "not", "not_eq",
                "nullptr", "operator", "or", "or_eq", "private", "protected", "public",
                "register", "reinterpret_cast", "requires", "return", "short", "signed",
                "sizeof", "static", "static_assert", "static_cast", "struct", "switch",
                "template", "this", "thread_local", "throw", "true", "try", "typedef",
                "typeid", "typename", "union", "unsigned", "using", "virtual", "void",
                "volatile", "wchar_t", "while", "xor", "xor_eq"};
            return keywords.contains(name);
        }

        std::string verilatorPublicMemberName(std::string_view svIdentifier)
        {
            std::string out;
            out.reserve(svIdentifier.size());
            for (std::size_t i = 0; i < svIdentifier.size(); ++i)
            {
                const char ch = svIdentifier[i];
                if (ch == '_' && i + 1 < svIdentifier.size() && svIdentifier[i + 1] == '_')
                {
                    out += "___05F";
                    ++i;
                    continue;
                }
                out.push_back(ch);
            }
            return out;
        }

        std::optional<ManifestPort> parseEmittedSvPortLine(std::string_view line)
        {
            static const std::regex kLogicPortRegex(
                R"(^\s*(input|output|inout)\s+(?:(wire|reg)\s+)?(?:(signed)\s+)?(?:\[(\d+):(\d+)\]\s+)?([A-Za-z_][A-Za-z0-9_]*)\s*,?\s*$)");

            std::match_results<std::string_view::const_iterator> match;
            if (!std::regex_match(line.begin(), line.end(), match, kLogicPortRegex))
            {
                return std::nullopt;
            }

            const int64_t msb = match[4].matched ? std::stoll(match[4].str()) : 0;
            const int64_t lsb = match[5].matched ? std::stoll(match[5].str()) : 0;
            return ManifestPort{
                match[6].str(),
                match[1].str(),
                match[4].matched ? (msb - lsb + 1) : 1,
                match[3].matched,
            };
        }

        std::vector<ManifestPort> parseEmittedSvPorts(const std::filesystem::path &svPath,
                                                      std::string_view moduleName)
        {
            std::ifstream stream(svPath);
            if (!stream)
            {
                throw std::runtime_error("Failed to open emitted SV module: " + svPath.string());
            }

            const std::string modulePrefix = "module " + std::string(moduleName);
            bool inPortList = false;
            std::vector<ManifestPort> ports;
            std::string line;
            while (std::getline(stream, line))
            {
                const std::string trimmed = trimCopy(line);
                if (!inPortList)
                {
                    if (trimmed.rfind(modulePrefix, 0) == 0 && trimmed.find('(') != std::string::npos)
                    {
                        inPortList = true;
                    }
                    continue;
                }
                if (trimmed == ");")
                {
                    break;
                }
                if (trimmed.empty() || trimmed.rfind("/*", 0) == 0 || trimmed.rfind("//", 0) == 0)
                {
                    continue;
                }

                const auto port = parseEmittedSvPortLine(trimmed);
                if (!port)
                {
                    throw std::runtime_error("Unsupported emitted SV port declaration in " +
                                             svPath.string() + ": " + trimmed);
                }
                ports.push_back(*port);
            }

            if (!inPortList || ports.empty())
            {
                throw std::runtime_error("Failed to parse emitted SV ports for module " +
                                         std::string(moduleName) + " from " + svPath.string());
            }
            return ports;
        }

        std::string formatShimPortDecl(const ManifestPort &port)
        {
            std::ostringstream out;
            out << port.direction << " wire ";
            if (port.isSigned)
            {
                out << "signed ";
            }
            if (port.width > 1)
            {
                out << "[" << (port.width - 1) << ":0] ";
            }
            out << port.name;
            return out.str();
        }

        UnitShimInfo buildUnitShim(const wolvrix::lib::grh::Graph &unitGraph,
                                   std::string_view emittedModuleName,
                                   const std::filesystem::path &emittedSvPath,
                                   std::string_view wrapperModuleName)
        {
            const std::vector<ManifestPort> emittedPorts = parseEmittedSvPorts(emittedSvPath, emittedModuleName);

            std::vector<ManifestPort> emittedInputs;
            std::vector<ManifestPort> emittedOutputs;
            std::vector<ManifestPort> emittedInouts;
            emittedInputs.reserve(emittedPorts.size());
            emittedOutputs.reserve(emittedPorts.size());
            emittedInouts.reserve(emittedPorts.size());
            for (const auto &port : emittedPorts)
            {
                if (port.direction == "input")
                {
                    emittedInputs.push_back(port);
                }
                else if (port.direction == "output")
                {
                    emittedOutputs.push_back(port);
                }
                else if (port.direction == "inout")
                {
                    emittedInouts.push_back(port);
                }
            }

            if (unitGraph.inputPorts().size() != emittedInputs.size() ||
                unitGraph.outputPorts().size() != emittedOutputs.size() ||
                unitGraph.inoutPorts().size() != emittedInouts.size())
            {
                throw std::runtime_error("Emitted SV port counts do not match graph ports for module " +
                                         unitGraph.symbol());
            }

            std::unordered_map<std::string, const wolvrix::lib::grh::Port *> graphInputsByName;
            std::unordered_map<std::string, const wolvrix::lib::grh::Port *> graphOutputsByName;
            std::unordered_map<std::string, const wolvrix::lib::grh::InoutPort *> graphInoutsByName;
            graphInputsByName.reserve(unitGraph.inputPorts().size());
            graphOutputsByName.reserve(unitGraph.outputPorts().size());
            graphInoutsByName.reserve(unitGraph.inoutPorts().size());
            for (const auto &port : unitGraph.inputPorts())
            {
                graphInputsByName.emplace(port.name, &port);
            }
            for (const auto &port : unitGraph.outputPorts())
            {
                graphOutputsByName.emplace(port.name, &port);
            }
            for (const auto &port : unitGraph.inoutPorts())
            {
                graphInoutsByName.emplace(port.name, &port);
            }

            UnitShimInfo shim;
            shim.wrapperModuleName = std::string(wrapperModuleName);
            shim.wrapperSourceSv =
                (std::filesystem::path("sv") / (shim.wrapperModuleName + ".sv")).generic_string();

            std::ostringstream wrapper;
            wrapper << "module " << shim.wrapperModuleName << " (\n";

            std::vector<std::pair<std::string, std::string>> connectionPairs;
            connectionPairs.reserve(emittedPorts.size());
            bool firstPort = true;
            std::unordered_set<std::string> seenGraphInputs;
            std::unordered_set<std::string> seenGraphOutputs;
            std::unordered_set<std::string> seenGraphInouts;
            seenGraphInputs.reserve(unitGraph.inputPorts().size());
            seenGraphOutputs.reserve(unitGraph.outputPorts().size());
            seenGraphInouts.reserve(unitGraph.inoutPorts().size());
            std::size_t inputOrdinal = 0;
            std::size_t outputOrdinal = 0;
            std::size_t inoutOrdinal = 0;

            for (const auto &emittedPort : emittedPorts)
            {
                ManifestPort wrapperPort;
                wrapperPort.direction = emittedPort.direction;
                wrapperPort.width = emittedPort.width;
                wrapperPort.isSigned = emittedPort.isSigned;

                if (emittedPort.direction == "input")
                {
                    const auto graphIt = graphInputsByName.find(emittedPort.name);
                    if (graphIt == graphInputsByName.end())
                    {
                        throw std::runtime_error("Input port name mismatch while building shim for module " +
                                                 unitGraph.symbol() + ": missing graph port " + emittedPort.name);
                    }
                    const auto &graphPort = *graphIt->second;
                    wrapperPort.name = "in_" + std::to_string(inputOrdinal++);
                    if (!seenGraphInputs.insert(graphPort.name).second)
                    {
                        throw std::runtime_error("Duplicate input port mapping while building shim for module " +
                                                 unitGraph.symbol() + ": " + graphPort.name);
                    }
                    if (unitGraph.valueWidth(graphPort.value) != emittedPort.width ||
                        unitGraph.valueSigned(graphPort.value) != emittedPort.isSigned)
                    {
                        throw std::runtime_error("Input port shape mismatch while building shim for module " +
                                                 unitGraph.symbol() + ": " + graphPort.name);
                    }
                    shim.inputPortByGraphName.emplace(graphPort.name, wrapperPort.name);
                }
                else if (emittedPort.direction == "output")
                {
                    const auto graphIt = graphOutputsByName.find(emittedPort.name);
                    if (graphIt == graphOutputsByName.end())
                    {
                        throw std::runtime_error("Output port name mismatch while building shim for module " +
                                                 unitGraph.symbol() + ": missing graph port " + emittedPort.name);
                    }
                    const auto &graphPort = *graphIt->second;
                    wrapperPort.name = "out_" + std::to_string(outputOrdinal++);
                    if (!seenGraphOutputs.insert(graphPort.name).second)
                    {
                        throw std::runtime_error("Duplicate output port mapping while building shim for module " +
                                                 unitGraph.symbol() + ": " + graphPort.name);
                    }
                    if (unitGraph.valueWidth(graphPort.value) != emittedPort.width ||
                        unitGraph.valueSigned(graphPort.value) != emittedPort.isSigned)
                    {
                        throw std::runtime_error("Output port shape mismatch while building shim for module " +
                                                 unitGraph.symbol() + ": " + graphPort.name);
                    }
                    shim.outputPortByGraphName.emplace(graphPort.name, wrapperPort.name);
                }
                else
                {
                    const auto graphIt = graphInoutsByName.find(emittedPort.name);
                    if (graphIt == graphInoutsByName.end())
                    {
                        throw std::runtime_error("Inout port name mismatch while building shim for module " +
                                                 unitGraph.symbol() + ": missing graph port " + emittedPort.name);
                    }
                    const auto &graphPort = *graphIt->second;
                    wrapperPort.name = "inout_" + std::to_string(inoutOrdinal++);
                    if (!seenGraphInouts.insert(graphPort.name).second)
                    {
                        throw std::runtime_error("Duplicate inout port mapping while building shim for module " +
                                                 unitGraph.symbol() + ": " + graphPort.name);
                    }
                    if (unitGraph.valueWidth(graphPort.out) != emittedPort.width ||
                        unitGraph.valueSigned(graphPort.out) != emittedPort.isSigned)
                    {
                        throw std::runtime_error("Inout port shape mismatch while building shim for module " +
                                                 unitGraph.symbol() + ": " + graphPort.name);
                    }
                    shim.inoutPortByGraphName.emplace(graphPort.name, wrapperPort.name);
                }

                shim.wrapperPorts.push_back(wrapperPort);
                connectionPairs.emplace_back(emittedPort.name, wrapperPort.name);

                if (!firstPort)
                {
                    wrapper << ",\n";
                }
                firstPort = false;
                wrapper << "  " << formatShimPortDecl(wrapperPort);
            }

            if (seenGraphInputs.size() != unitGraph.inputPorts().size() ||
                seenGraphOutputs.size() != unitGraph.outputPorts().size() ||
                seenGraphInouts.size() != unitGraph.inoutPorts().size())
            {
                throw std::runtime_error("Failed to map every graph port by exact SV name for module " +
                                         unitGraph.symbol());
            }

            wrapper << "\n);\n\n";
            wrapper << "  " << emittedModuleName << " inner (\n";
            for (std::size_t i = 0; i < connectionPairs.size(); ++i)
            {
                const auto &[innerPort, wrapperPort] = connectionPairs[i];
                wrapper << "    ." << innerPort << "(" << wrapperPort << ")";
                if (i + 1 != connectionPairs.size())
                {
                    wrapper << ",";
                }
                wrapper << "\n";
            }
            wrapper << "  );\n";
            wrapper << "endmodule\n";
            shim.wrapperSvText = wrapper.str();
            return shim;
        }

        CppSignalDesc cppSignalDesc(int64_t width, bool grhSim = false)
        {
            if (grhSim)
            {
                if (width <= 1) return {"bool", false, 0};
                if (width <= 8) return {"std::uint8_t", false, 0};
                if (width <= 16) return {"std::uint16_t", false, 0};
                if (width <= 32) return {"std::uint32_t", false, 0};
                if (width <= 64) return {"std::uint64_t", false, 0};
                const auto words = static_cast<std::size_t>((width + 63) / 64);
                return {"std::array<std::uint64_t, " + std::to_string(words) + ">", true, words};
            }
            if (width <= 8)
            {
                return {"CData", false, 0};
            }
            if (width <= 16)
            {
                return {"SData", false, 0};
            }
            if (width <= 32)
            {
                return {"IData", false, 0};
            }
            if (width <= 64)
            {
                return {"QData", false, 0};
            }
            const std::size_t words = static_cast<std::size_t>((width + 31) / 32);
            return {"std::array<WData, " + std::to_string(words) + ">", true, words};
        }

        std::vector<uint32_t> parseConstWords(std::string_view literal, int64_t width)
        {
            if (width <= 0)
            {
                return {};
            }
            slang::SVInt value = slang::SVInt::fromString(std::string(literal));
            value = value.resize(static_cast<slang::bitwidth_t>(width));
            const std::size_t words = static_cast<std::size_t>((width + 31) / 32);
            std::vector<uint32_t> out(words, 0);
            for (int64_t bit = 0; bit < width; ++bit)
            {
                const char bitChar = static_cast<char>(std::tolower(
                    static_cast<unsigned char>(value[static_cast<int32_t>(bit)].toChar())));
                if (bitChar == '1')
                {
                    out[static_cast<std::size_t>(bit / 32)] |= (uint32_t(1) << static_cast<uint32_t>(bit % 32));
                }
            }
            return out;
        }

        std::string cppConstLiteral(std::string_view literal, int64_t width, bool grhSim = false)
        {
            const auto desc = cppSignalDesc(width, grhSim);
            const std::vector<uint32_t> words = parseConstWords(literal, width);
            std::ostringstream out;
            if (!desc.isWide)
            {
                uint64_t value = 0;
                if (!words.empty())
                {
                    value = words[0];
                    if (words.size() > 1)
                    {
                        value |= (static_cast<uint64_t>(words[1]) << 32u);
                    }
                }
                out << "static_cast<" << desc.typeName << ">(0x" << std::hex << value << "ULL)";
                return out.str();
            }
            out << desc.typeName << "{";
            for (std::size_t i = 0; i < words.size(); i += grhSim ? 2 : 1)
            {
                if (i != 0)
                {
                    out << ", ";
                }
                if (grhSim)
                {
                    uint64_t word = words[i];
                    if (i + 1 < words.size()) word |= uint64_t(words[i + 1]) << 32;
                    out << "static_cast<std::uint64_t>(0x" << std::hex << word << "ULL)";
                }
                else out << "static_cast<WData>(0x" << std::hex << words[i] << "U)";
            }
            out << "}";
            return out.str();
        }

        std::optional<std::string> findConstValue(const wolvrix::lib::grh::Graph &graph,
                                                  wolvrix::lib::grh::ValueId valueId)
        {
            const auto def = graph.valueDef(valueId);
            if (!def.valid() || graph.opKind(def) != wolvrix::lib::grh::OperationKind::kConstant)
            {
                return std::nullopt;
            }
            return getAttribute<std::string>(graph.getOperation(def), "constValue");
        }

        struct OutputProvenance
        {
            bool effect = false;
            bool state = false;
        };

        bool isEffectTransparentCombOp(wolvrix::lib::grh::OperationKind kind)
        {
            switch (kind)
            {
            case wolvrix::lib::grh::OperationKind::kAdd:
            case wolvrix::lib::grh::OperationKind::kSub:
            case wolvrix::lib::grh::OperationKind::kMul:
            case wolvrix::lib::grh::OperationKind::kDiv:
            case wolvrix::lib::grh::OperationKind::kMod:
            case wolvrix::lib::grh::OperationKind::kEq:
            case wolvrix::lib::grh::OperationKind::kNe:
            case wolvrix::lib::grh::OperationKind::kCaseEq:
            case wolvrix::lib::grh::OperationKind::kCaseNe:
            case wolvrix::lib::grh::OperationKind::kWildcardEq:
            case wolvrix::lib::grh::OperationKind::kWildcardNe:
            case wolvrix::lib::grh::OperationKind::kLt:
            case wolvrix::lib::grh::OperationKind::kLe:
            case wolvrix::lib::grh::OperationKind::kGt:
            case wolvrix::lib::grh::OperationKind::kGe:
            case wolvrix::lib::grh::OperationKind::kAnd:
            case wolvrix::lib::grh::OperationKind::kOr:
            case wolvrix::lib::grh::OperationKind::kXor:
            case wolvrix::lib::grh::OperationKind::kXnor:
            case wolvrix::lib::grh::OperationKind::kNot:
            case wolvrix::lib::grh::OperationKind::kLogicAnd:
            case wolvrix::lib::grh::OperationKind::kLogicOr:
            case wolvrix::lib::grh::OperationKind::kLogicNot:
            case wolvrix::lib::grh::OperationKind::kReduceAnd:
            case wolvrix::lib::grh::OperationKind::kReduceOr:
            case wolvrix::lib::grh::OperationKind::kReduceXor:
            case wolvrix::lib::grh::OperationKind::kReduceNor:
            case wolvrix::lib::grh::OperationKind::kReduceNand:
            case wolvrix::lib::grh::OperationKind::kReduceXnor:
            case wolvrix::lib::grh::OperationKind::kShl:
            case wolvrix::lib::grh::OperationKind::kLShr:
            case wolvrix::lib::grh::OperationKind::kAShr:
            case wolvrix::lib::grh::OperationKind::kMux:
            case wolvrix::lib::grh::OperationKind::kAssign:
            case wolvrix::lib::grh::OperationKind::kConcat:
            case wolvrix::lib::grh::OperationKind::kReplicate:
            case wolvrix::lib::grh::OperationKind::kSliceStatic:
            case wolvrix::lib::grh::OperationKind::kSliceDynamic:
            case wolvrix::lib::grh::OperationKind::kSliceArray:
                return true;
            default:
                return false;
            }
        }

        using OutputProvenanceMemo = std::unordered_map<wolvrix::lib::grh::ValueId,
                                                        OutputProvenance,
                                                        wolvrix::lib::grh::ValueIdHash>;

        OutputProvenance outputProvenance(const wolvrix::lib::grh::Graph &graph,
                                          wolvrix::lib::grh::ValueId output,
                                          OutputProvenanceMemo &memo)
        {
            std::unordered_set<wolvrix::lib::grh::ValueId, wolvrix::lib::grh::ValueIdHash> visiting;
            auto visit = [&](auto &&self, wolvrix::lib::grh::ValueId value) -> OutputProvenance {
                if (!value.valid() || value.graph != graph.id())
                {
                    return {};
                }
                if (const auto memoIt = memo.find(value); memoIt != memo.end())
                {
                    return memoIt->second;
                }
                if (!visiting.insert(value).second)
                {
                    return {false, true};
                }

                OutputProvenance provenance;
                const auto def = graph.valueDef(value);
                if (def.valid())
                {
                    const auto kind = graph.opKind(def);
                    if (kind == wolvrix::lib::grh::OperationKind::kDpicCall ||
                        kind == wolvrix::lib::grh::OperationKind::kSystemTask)
                    {
                        provenance.effect = true;
                    }
                    else if (kind == wolvrix::lib::grh::OperationKind::kConstant)
                    {
                        provenance = {};
                    }
                    else if (isEffectTransparentCombOp(kind) ||
                             (kind == wolvrix::lib::grh::OperationKind::kSystemFunction &&
                              !getAttribute<bool>(graph.getOperation(def), "hasSideEffects").value_or(false)))
                    {
                        for (const auto operand : graph.opOperands(def))
                        {
                            const auto operandProvenance = self(self, operand);
                            provenance.effect = provenance.effect || operandProvenance.effect;
                            provenance.state = provenance.state || operandProvenance.state;
                        }
                    }
                    else
                    {
                        provenance.state = true;
                        for (const auto operand : graph.opOperands(def))
                        {
                            const auto operandProvenance = self(self, operand);
                            provenance.effect = provenance.effect || operandProvenance.effect;
                            provenance.state = provenance.state || operandProvenance.state;
                        }
                    }
                }

                visiting.erase(value);
                memo.emplace(value, provenance);
                return provenance;
            };
            return visit(visit, output);
        }

        struct WrapperCode
        {
            std::string header;
            struct SourceFile
            {
                std::string filename;
                std::string contents;
            };
            std::vector<SourceFile> sources;
        };

        struct BuildGlueCode
        {
            std::string smokeMain;
            std::string unitsMk;
            std::string makefile;
        };

        template <typename Entry, typename SizeFn>
        std::vector<std::vector<std::size_t>> chunkEntriesByEstimatedSize(const std::vector<Entry> &entries,
                                                                          SizeFn sizeFn,
                                                                          std::size_t targetBytes)
        {
            std::vector<std::vector<std::size_t>> chunks;
            std::vector<std::size_t> current;
            std::size_t currentBytes = 0;
            for (std::size_t i = 0; i < entries.size(); ++i)
            {
                const std::size_t entryBytes = std::max<std::size_t>(1, sizeFn(entries[i]));
                if (!current.empty() && currentBytes + entryBytes > targetBytes)
                {
                    chunks.push_back(std::move(current));
                    current.clear();
                    currentBytes = 0;
                }
                current.push_back(i);
                currentBytes += entryBytes;
            }
            if (!current.empty())
            {
                chunks.push_back(std::move(current));
            }
            return chunks;
        }

        struct DeferNegedgeWordGuard
        {
            std::size_t edgeIdx;
            std::string repInstanceName;
            std::string repPortName;
            std::string driverInstanceName;
            std::string driverPortName;
            std::size_t wordIndex;
            std::uint64_t mask;
        };

        struct DeferNegedgePortGuard
        {
            std::string instanceName;
            std::string portName;
            std::string driverInstanceName;
            std::string driverPortName;
        };

        struct DeferNegedgePlan
        {
            bool enabled = false;
            std::string clockTopPort;
            std::vector<std::size_t> negMutableConnectionIndices;
            std::size_t rawSliceGuardCount = 0;
            std::size_t guardedEdges = 0;
            std::vector<DeferNegedgeWordGuard> wordGuards;
            std::vector<DeferNegedgePortGuard> portGuards;
            std::unordered_map<std::string, std::string> singleEvalFusedClockShimPortByInstance;
        };

        DeferNegedgePlan buildDeferNegedgePlan(
            const wolvrix::lib::grh::Design &design,
            const PackageManifest &manifest,
            const std::unordered_map<std::string, UnitShimInfo> &unitShimByInstance,
            bool repcutSingleEvalFused = false,
            bool inputDirtyTracking = false)
        {
            using wolvrix::lib::grh::Operation;
            using wolvrix::lib::grh::OperationId;
            using wolvrix::lib::grh::OperationKind;
            using wolvrix::lib::grh::ValueId;
            using wolvrix::lib::grh::ValueIdHash;

            DeferNegedgePlan plan;
            if (manifest.units.empty())
            {
                return plan;
            }
            for (const auto &unit : manifest.units)
            {
                if (unit.phase != ManifestUnit::Phase::Normal)
                {
                    return plan;
                }
            }

            using Endpoint = std::pair<std::string, std::string>;
            std::map<Endpoint, std::size_t> incomingEdgeByUnitPort;
            std::set<Endpoint> trackedOutputs;
            std::set<Endpoint> trackedInputs;
            for (const auto &unit : manifest.units)
            {
                for (const auto &outPort : unit.trackedOutputPorts)
                {
                    trackedOutputs.insert({unit.instanceName, outPort});
                }
                for (const auto &inPort : unit.trackedInputPorts)
                {
                    trackedInputs.insert({unit.instanceName, inPort});
                }
            }
            for (std::size_t edgeIdx = 0; edgeIdx < manifest.connections.size(); ++edgeIdx)
            {
                const auto &edge = manifest.connections[edgeIdx];
                if (edge.driver.kind == DriverDesc::Kind::Top)
                {
                    for (const auto &sink : edge.sinks)
                    {
                        if (sink.kind == SinkDesc::Kind::Top)
                        {
                            return plan;
                        }
                    }
                }
                if (edge.kind == "unit_to_unit")
                {
                    if (edge.publishPhase != ManifestEdge::PublishPhase::Final ||
                        !trackedOutputs.contains({edge.driver.instanceName, edge.driver.portName}))
                    {
                        return plan;
                    }
                }
                for (const auto &sink : edge.sinks)
                {
                    if (sink.kind == SinkDesc::Kind::Unit)
                    {
                        incomingEdgeByUnitPort[{sink.instanceName, sink.portName}] = edgeIdx;
                    }
                }
            }

            std::unordered_map<std::string, int64_t> topInputWidthByName;
            for (const auto &port : manifest.topInputs)
            {
                topInputWidthByName.emplace(port.name, port.width);
            }

            auto extractOpEvents = [](const Operation &op)
            {
                struct OpEvents
                {
                    std::vector<std::string> edges;
                    std::vector<ValueId> values;
                } info;
                info.edges = getAttribute<std::vector<std::string>>(op, "eventEdge")
                                 .value_or(std::vector<std::string>{});
                if (info.edges.empty())
                {
                    return info;
                }
                const auto operands = op.operands();
                std::size_t eventStart = operands.size();
                switch (op.kind())
                {
                case OperationKind::kRegisterWritePort:
                    eventStart = 3;
                    break;
                case OperationKind::kMemoryWritePort:
                    eventStart = 4;
                    break;
                case OperationKind::kBehaviorStateGroup:
                    eventStart = operands.size() - 1;
                    break;
                case OperationKind::kMemoryFillPort:
                    eventStart = 2;
                    break;
                case OperationKind::kSystemTask:
                case OperationKind::kDpicCall:
                    eventStart = operands.size() >= info.edges.size()
                                     ? (operands.size() - info.edges.size())
                                     : operands.size();
                    break;
                default:
                    eventStart = operands.size();
                    break;
                }
                const std::size_t eventCount =
                    std::min(info.edges.size(), operands.size() - std::min(eventStart, operands.size()));
                info.values.reserve(eventCount);
                for (std::size_t i = 0; i < eventCount; ++i)
                {
                    info.values.push_back(operands[eventStart + i]);
                }
                info.edges.resize(eventCount);
                return info;
            };

            std::unordered_map<std::string, std::size_t> clockCandidateVotes;
            for (const auto &unit : manifest.units)
            {
                const auto *unitGraph = design.findGraph(unit.moduleGraphName);
                const auto shimIt = unitShimByInstance.find(unit.instanceName);
                if (!unitGraph || shimIt == unitShimByInstance.end())
                {
                    return plan;
                }
                const auto &shim = shimIt->second;
                std::unordered_map<ValueId, std::string, ValueIdHash> top1BitByValue;
                std::unordered_map<ValueId, std::size_t, ValueIdHash> valuePortCount;
                for (const auto &port : unitGraph->inputPorts())
                {
                    ++valuePortCount[port.value];
                }
                for (const auto &port : unitGraph->inputPorts())
                {
                    if (valuePortCount[port.value] != 1 || unitGraph->valueWidth(port.value) != 1)
                    {
                        continue;
                    }
                    const auto shimPortIt = shim.inputPortByGraphName.find(port.name);
                    if (shimPortIt == shim.inputPortByGraphName.end())
                    {
                        continue;
                    }
                    const auto edgeIt = incomingEdgeByUnitPort.find({unit.instanceName, shimPortIt->second});
                    if (edgeIt == incomingEdgeByUnitPort.end())
                    {
                        continue;
                    }
                    const auto &edge = manifest.connections[edgeIt->second];
                    if (edge.driver.kind == DriverDesc::Kind::Top &&
                        topInputWidthByName[edge.driver.portName] == 1)
                    {
                        top1BitByValue.emplace(port.value, edge.driver.portName);
                    }
                }
                for (const auto opId : unitGraph->operations())
                {
                    const auto events = extractOpEvents(unitGraph->getOperation(opId));
                    for (const auto evVal : events.values)
                    {
                        if (const auto topIt = top1BitByValue.find(evVal); topIt != top1BitByValue.end())
                        {
                            ++clockCandidateVotes[topIt->second];
                        }
                    }
                }
            }

            std::string bestClock;
            std::size_t bestVotes = 0;
            std::size_t secondVotes = 0;
            for (const auto &[candName, votes] : clockCandidateVotes)
            {
                if (votes > bestVotes)
                {
                    secondVotes = bestVotes;
                    bestVotes = votes;
                    bestClock = candName;
                }
                else if (votes > secondVotes)
                {
                    secondVotes = votes;
                }
            }
            if (bestClock.empty() || bestVotes == 0 || bestVotes <= secondVotes)
            {
                return plan;
            }

            using SliceKey = std::tuple<std::size_t, std::size_t, std::size_t>;
            std::set<SliceKey> uniqueSliceKeys;
            std::set<Endpoint> uniquePortGuards;
            std::set<std::size_t> negMutableEdges;
            using Mask = std::vector<bool>;
            std::vector<Mask> zeroBits(manifest.connections.size());

            auto checkConstZeroState = [](const wolvrix::lib::grh::Graph &g, ValueId v) -> int
            {
                // Returns 1 if known constant == 0, 2 if known constant != 0, 0 otherwise.
                if (!v.valid() || v.graph != g.id())
                {
                    return 0;
                }
                const auto def = g.valueDef(v);
                if (!def.valid() || g.opKind(def) != OperationKind::kConstant)
                {
                    return 0;
                }
                const auto lit = getAttribute<std::string>(g.getOperation(def), "constValue");
                if (!lit)
                {
                    return 0;
                }
                try
                {
                    const auto sv = slang::SVInt::fromString(*lit);
                    if (sv.hasUnknown())
                    {
                        return 0;
                    }
                    return sv == 0 ? 1 : 2;
                }
                catch (...)
                {
                    return 0;
                }
            };

            auto zeroMask = [&](const auto &graph, const std::string &instance, const auto &clocks,
                                const auto &ports, const auto &aliases, auto &memo, auto &visiting,
                                auto &&self, ValueId v) -> Mask
            {
                if (!v.valid() || v.graph != graph.id() || graph.valueWidth(v) <= 0) return {};
                if (const auto it = memo.find(v); it != memo.end()) return it->second;
                Mask result(graph.valueWidth(v), false);
                if (aliases.contains(v) || !visiting.insert(v).second) return result;
                const auto input = ports.find(v);
                const auto def = graph.valueDef(v);
                if (input != ports.end())
                {
                    const auto &mask = zeroBits[incomingEdgeByUnitPort.at({instance, input->second})];
                    if (mask.size() == result.size()) result = mask;
                }
                else if (clocks.contains(v)) std::fill(result.begin(), result.end(), true);
                else if (def.valid())
                {
                    const auto op = graph.getOperation(def);
                    const auto args = op.operands();
                    const auto kind = op.kind();
                    auto child = [&](std::size_t i) {
                        return self(graph, instance, clocks, ports, aliases, memo, visiting, self, args[i]);
                    };
                    auto all = [](const Mask &m) { return !m.empty() && std::all_of(m.begin(), m.end(), [](bool b){ return b; }); };
                    if (kind == OperationKind::kConstant)
                    {
                        auto literal = getAttribute<std::string>(op, "constValue");
                        if (literal) try {
                            auto sv = slang::SVInt::fromString(*literal);
                            if (!sv.hasUnknown() && sv.getBitWidth() == result.size())
                                for (std::size_t i = 0; i < result.size(); ++i)
                                    result[i] = sv[static_cast<int32_t>(i)].value == 0;
                        } catch (const std::exception &) {}
                    }
                    else if (kind == OperationKind::kConcat)
                    {
                        Mask concat;
                        for (std::size_t i = args.size(); i > 0; --i) {
                            auto m = child(i-1);
                            concat.insert(concat.end(), m.begin(), m.end());
                        }
                        if (concat.size() == result.size()) result = std::move(concat);
                    }
                    else if (args.size() == 1)
                    {
                        if (kind == OperationKind::kAssign || kind == OperationKind::kSliceStatic ||
                            kind == OperationKind::kReplicate || kind == OperationKind::kReduceOr ||
                            kind == OperationKind::kReduceXor || kind == OperationKind::kReduceAnd)
                        {
                            auto m = child(0);
                            if (kind == OperationKind::kAssign && result.size() == m.size()) result = m;
                            else if (kind == OperationKind::kSliceStatic)
                            {
                                const auto lo = getAttribute<int64_t>(op, "sliceStart");
                                const auto hi = getAttribute<int64_t>(op, "sliceEnd");
                                if (lo && hi && *lo >= 0 && *hi >= *lo && static_cast<uint64_t>(*hi) < m.size()
                                    && static_cast<uint64_t>(*hi - *lo + 1) == result.size())
                                    std::copy_n(m.begin() + *lo, result.size(), result.begin());
                            }
                            else if (kind == OperationKind::kReplicate && !m.empty())
                                for (std::size_t i = 0; i < result.size(); ++i) result[i] = m[i % m.size()];
                            else if (kind == OperationKind::kReduceAnd)
                                result[0] = std::find(m.begin(), m.end(), true) != m.end();
                            else if (kind == OperationKind::kReduceOr || kind == OperationKind::kReduceXor)
                                result[0] = all(m);
                        }
                    }
                    else if (args.size() == 2 && (kind == OperationKind::kAnd || kind == OperationKind::kOr ||
                             kind == OperationKind::kXor || kind == OperationKind::kLogicAnd || kind == OperationKind::kLogicOr))
                    {
                        auto a = child(0), b = child(1);
                        if (kind == OperationKind::kLogicAnd) result[0] = all(a) || all(b);
                        else if (kind == OperationKind::kLogicOr) result[0] = all(a) && all(b);
                        else if (a.size() == result.size() && b.size() == result.size())
                            for (std::size_t i = 0; i < result.size(); ++i)
                                result[i] = kind == OperationKind::kAnd ? a[i] || b[i] : a[i] && b[i];
                    }
                    else if (kind == OperationKind::kMux && args.size() == 3)
                    {
                        auto condition = child(0);
                        auto yes = child(1), no = child(2);
                        if (yes.size() == result.size() && no.size() == result.size()) {
                            if (condition.size() == 1 && condition[0]) result = no;
                            else if (condition.size() == 1 && checkConstZeroState(graph, args[0]) == 2) result = yes;
                            else for (std::size_t i = 0; i < result.size(); ++i) result[i] = yes[i] && no[i];
                        }
                    }
                }
                visiting.erase(v);
                memo.emplace(v, result);
                return result;
            };

            // Propagate zero-when-clock-low across unit_to_unit edges to fixed point.
            for (bool grew = true; grew;)
            {
                grew = false;
                for (const auto &unit : manifest.units)
                {
                    const auto *unitGraph = design.findGraph(unit.moduleGraphName);
                    const auto &shim = unitShimByInstance.at(unit.instanceName);
                    std::unordered_set<ValueId, ValueIdHash> clockInputValues;
                    std::unordered_map<ValueId, std::string, ValueIdHash> u2uPortByValue;
                    std::unordered_set<ValueId, ValueIdHash> seen, aliases;
                    for (const auto &port : unitGraph->inputPorts())
                    {
                        if (!seen.insert(port.value).second) aliases.insert(port.value);
                        const auto &shimPort = shim.inputPortByGraphName.at(port.name);
                        const auto edgeIt = incomingEdgeByUnitPort.find({unit.instanceName, shimPort});
                        if (edgeIt == incomingEdgeByUnitPort.end())
                        {
                            continue;
                        }
                        const auto &edge = manifest.connections[edgeIt->second];
                        if (edge.driver.kind == DriverDesc::Kind::Top && edge.driver.portName == bestClock)
                        {
                            clockInputValues.insert(port.value);
                        }
                        else if (edge.driver.kind == DriverDesc::Kind::Unit)
                        {
                            u2uPortByValue.emplace(port.value, shimPort);
                        }
                    }
                    std::unordered_map<std::string, ValueId> outputValueByShimPort;
                    for (const auto &port : unitGraph->outputPorts())
                    {
                        outputValueByShimPort.emplace(shim.outputPortByGraphName.at(port.name), port.value);
                    }
                    std::unordered_map<ValueId, Mask, ValueIdHash> memo;
                    std::unordered_set<ValueId, ValueIdHash> visiting;
                    for (const auto &edge : manifest.connections)
                    {
                        if (edge.kind != "unit_to_unit" || edge.driver.instanceName != unit.instanceName)
                        {
                            continue;
                        }
                        const auto outIt = outputValueByShimPort.find(edge.driver.portName);
                        if (outIt == outputValueByShimPort.end())
                        {
                            continue;
                        }
                        auto m = zeroMask(*unitGraph, unit.instanceName, clockInputValues, u2uPortByValue,
                                          aliases, memo, visiting, zeroMask, outIt->second);
                        auto &prior = zeroBits[&edge - manifest.connections.data()];
                        if (prior.empty()) prior.resize(m.size(), false);
                        for (std::size_t i = 0; i < m.size(); ++i)
                            if (m[i] && !prior[i]) { prior[i] = true; grew = true; }
                    }
                }
            }

            for (const auto &unit : manifest.units)
            {
                const auto *unitGraph = design.findGraph(unit.moduleGraphName);
                const auto &shim = unitShimByInstance.at(unit.instanceName);

                std::unordered_set<ValueId, ValueIdHash> clockInputValues;
                std::unordered_map<ValueId, std::string, ValueIdHash> u2uPortByValue;
                std::unordered_set<ValueId, ValueIdHash> aliasedInputValues;
                std::unordered_map<ValueId, std::size_t, ValueIdHash> inputAliases;
                for (const auto &port : unitGraph->inputPorts())
                {
                    if (++inputAliases[port.value] > 1)
                    {
                        aliasedInputValues.insert(port.value);
                    }
                }
                for (const auto &port : unitGraph->inputPorts())
                {
                    const auto &shimPort = shim.inputPortByGraphName.at(port.name);
                    const auto edgeIt = incomingEdgeByUnitPort.find({unit.instanceName, shimPort});
                    if (edgeIt == incomingEdgeByUnitPort.end())
                    {
                        continue;
                    }
                    const auto &edge = manifest.connections[edgeIt->second];
                    if (edge.driver.kind == DriverDesc::Kind::Top && edge.driver.portName == bestClock)
                    {
                        clockInputValues.insert(port.value);
                    }
                    else if (edge.driver.kind == DriverDesc::Kind::Unit)
                    {
                        u2uPortByValue.emplace(port.value, shimPort);
                    }
                }

                std::unordered_map<std::string, std::vector<OperationId>> regWrites;
                std::unordered_map<std::string, std::vector<OperationId>> memWrites;
                for (const auto opId : unitGraph->operations())
                {
                    const auto op = unitGraph->getOperation(opId);
                    switch (op.kind())
                    {
                    case OperationKind::kRegisterWritePort:
                        if (const auto sym = getAttribute<std::string>(op, "regSymbol"))
                        {
                            regWrites[*sym].push_back(opId);
                        }
                        break;
                    case OperationKind::kMemoryWritePort:
                    case OperationKind::kMemoryFillPort:
                    case OperationKind::kBehaviorStateGroup:
                        if (const auto sym = getAttribute<std::string>(op, "memSymbol"))
                        {
                            memWrites[*sym].push_back(opId);
                        }
                        break;
                    default:
                        break;
                    }
                }

                std::unordered_map<ValueId, Mask, ValueIdHash> zeroClockLowMemo;
                std::unordered_set<ValueId, ValueIdHash> zeroClockLowVisiting;
                decltype(zeroClockLowMemo) localZeroMemo;
                const decltype(u2uPortByValue) noRemoteInputs;
                auto isZeroWhenClockLow = [&](ValueId v, bool includeRemote) -> bool
                {
                    if (!v.valid() || v.graph != unitGraph->id() || unitGraph->valueWidth(v) != 1)
                    {
                        return false;
                    }
                    return zeroMask(*unitGraph, unit.instanceName, clockInputValues,
                                    includeRemote ? u2uPortByValue : noRemoteInputs, aliasedInputValues,
                                    includeRemote ? zeroClockLowMemo : localZeroMemo,
                                    zeroClockLowVisiting, zeroMask, v)[0];
                };

                auto unwrapSingleAssign = [&](ValueId v) -> ValueId
                {
                    std::unordered_set<ValueId, ValueIdHash> seen;
                    while (v.valid() && v.graph == unitGraph->id() && !clockInputValues.contains(v) &&
                           !u2uPortByValue.contains(v) && seen.insert(v).second)
                    {
                        const auto def = unitGraph->valueDef(v);
                        if (!def.valid() || unitGraph->opKind(def) != OperationKind::kAssign)
                        {
                            break;
                        }
                        const auto opnds = unitGraph->opOperands(def);
                        if (opnds.size() != 1)
                        {
                            break;
                        }
                        v = opnds.front();
                    }
                    return v;
                };

                auto addU2USliceKeys = [&](ValueId uVal, int64_t lo, int64_t hi, std::vector<SliceKey> &outKeys) -> bool
                {
                    if (aliasedInputValues.contains(uVal) || lo < 0 || hi < lo)
                    {
                        return false;
                    }
                    const int64_t totalWidth = unitGraph->valueWidth(uVal);
                    if (totalWidth <= 0 || hi >= totalWidth)
                    {
                        return false;
                    }
                    const auto portIt = u2uPortByValue.find(uVal);
                    if (portIt == u2uPortByValue.end())
                    {
                        return false;
                    }
                    const auto edgeIt = incomingEdgeByUnitPort.find({unit.instanceName, portIt->second});
                    if (edgeIt == incomingEdgeByUnitPort.end())
                    {
                        return false;
                    }
                    std::size_t cur = static_cast<std::size_t>(lo);
                    const std::size_t endBit = static_cast<std::size_t>(hi);
                    while (cur <= endBit)
                    {
                        const std::size_t remInWord = 64u - (cur % 64u);
                        const std::size_t remTotal = endBit - cur + 1u;
                        const std::size_t chunkWidth = std::min(remInWord, remTotal);
                        outKeys.emplace_back(edgeIt->second, cur, chunkWidth);
                        cur += chunkWidth;
                    }
                    return true;
                };

                struct WriteGuardInfo
                {
                    bool ok = false;
                    std::vector<SliceKey> slices;
                };
                std::unordered_map<OperationId, WriteGuardInfo, wolvrix::lib::grh::OperationIdHash> writeGuardedMemo;
                std::unordered_set<OperationId, wolvrix::lib::grh::OperationIdHash> writeGuardedVisiting;

                bool internalDelivery = false;
                auto checkWriteGuarded = [&](auto &&checkSelf, OperationId wId) -> WriteGuardInfo
                {
                    if (const auto it = writeGuardedMemo.find(wId); it != writeGuardedMemo.end())
                    {
                        return it->second;
                    }
                    if (!writeGuardedVisiting.insert(wId).second)
                    {
                        return WriteGuardInfo{false, {}};
                    }

                    auto collectEventSliceGuards = [&](ValueId evVal, std::vector<SliceKey> &outKeys) -> bool
                    {
                        std::unordered_set<ValueId, ValueIdHash> visited;
                        auto walk = [&](auto &&self, ValueId v) -> bool
                        {
                            if (!v.valid() || v.graph != unitGraph->id())
                            {
                                return true;
                            }
                            if (!visited.insert(v).second)
                            {
                                return true;
                            }
                            if (clockInputValues.contains(v))
                            {
                                return false;
                            }
                            if (u2uPortByValue.contains(v))
                            {
                                const int64_t w = unitGraph->valueWidth(v);
                                return w > 0 && w <= 64 && addU2USliceKeys(v, 0, w - 1, outKeys);
                            }
                            const auto def = unitGraph->valueDef(v);
                            if (!def.valid())
                            {
                                return true;
                            }
                            const auto op = unitGraph->getOperation(def);
                            const auto kind = op.kind();
                            if (kind == OperationKind::kConstant)
                            {
                                return true;
                            }
                            if (kind == OperationKind::kRegisterReadPort)
                            {
                                const auto sym = getAttribute<std::string>(op, "regSymbol");
                                if (!sym)
                                {
                                    return false;
                                }
                                const auto wIt = regWrites.find(*sym);
                                if (wIt == regWrites.end())
                                {
                                    return true;
                                }
                                for (const auto depWId : wIt->second)
                                {
                                    const WriteGuardInfo depInfo = checkSelf(checkSelf, depWId);
                                    if (!depInfo.ok)
                                    {
                                        return false;
                                    }
                                    outKeys.insert(outKeys.end(), depInfo.slices.begin(), depInfo.slices.end());
                                }
                                return true;
                            }
                            if (kind == OperationKind::kSliceStatic && op.operands().size() == 1)
                            {
                                const ValueId src = unwrapSingleAssign(op.operands().front());
                                if (u2uPortByValue.contains(src) && !clockInputValues.contains(src))
                                {
                                    const auto lo = getAttribute<int64_t>(op, "sliceStart");
                                    const auto hi = getAttribute<int64_t>(op, "sliceEnd");
                                    if (lo && hi && addU2USliceKeys(src, *lo, *hi, outKeys))
                                    {
                                        return true;
                                    }
                                }
                            }
                            if (isEffectTransparentCombOp(kind) ||
                                (kind == OperationKind::kSystemFunction &&
                                 !getAttribute<bool>(op, "hasSideEffects").value_or(false)))
                            {
                                for (const auto opnd : op.operands())
                                {
                                    if (!self(self, opnd))
                                    {
                                        return false;
                                    }
                                }
                                return true;
                            }
                            return false;
                        };
                        return walk(walk, evVal);
                    };

                    WriteGuardInfo res;
                    const auto events = extractOpEvents(unitGraph->getOperation(wId));
                    if (!events.edges.empty())
                    {
                        bool allOk = true;
                        std::set<SliceKey> dedupSlices;
                        for (std::size_t i = 0; i < events.edges.size(); ++i)
                        {
                            if (events.edges[i] == "posedge" &&
                                isZeroWhenClockLow(events.values[i], false))
                            {
                                continue;
                            }
                            // A transported clock can rise at the receiver on its falling half-step.
                            // Deliver the resulting internal state before the fused rising evaluation.
                            // Host-visible effects instead need their input slice checked before deferral.
                            if (internalDelivery && events.edges[i] == "posedge" &&
                                isZeroWhenClockLow(events.values[i], true))
                            {
                                allOk = false;
                                break;
                            }
                            std::vector<SliceKey> evSlices;
                            if (!collectEventSliceGuards(events.values[i], evSlices))
                            {
                                allOk = false;
                                break;
                            }
                            dedupSlices.insert(evSlices.begin(), evSlices.end());
                        }
                        if (allOk)
                        {
                            res.ok = true;
                            res.slices.assign(dedupSlices.begin(), dedupSlices.end());
                        }
                    }
                    writeGuardedVisiting.erase(wId);
                    writeGuardedMemo.emplace(wId, res);
                    return res;
                };

                auto isWriteGuardedOrImpossibleOnNegedge = [&](OperationId wId) -> bool
                {
                    const WriteGuardInfo info = checkWriteGuarded(checkWriteGuarded, wId);
                    if (!info.ok)
                    {
                        return false;
                    }
                    uniqueSliceKeys.insert(info.slices.begin(), info.slices.end());
                    return true;
                };

                struct ConeSensitivity
                {
                    bool intrinsicNeg = false;
                    bool untrackedU2U = false;
                    std::set<std::string> trackedU2UPorts;
                    std::set<SliceKey> u2uSliceKeys;
                    bool anyChange() const noexcept
                    {
                        return intrinsicNeg || untrackedU2U || !trackedU2UPorts.empty() || !u2uSliceKeys.empty();
                    }
                };
                std::unordered_map<ValueId, ConeSensitivity, ValueIdHash> coneMemo;
                std::unordered_set<ValueId, ValueIdHash> coneVisiting;
                auto analyzeCone = [&](auto &&self, ValueId v) -> ConeSensitivity
                {
                    if (!v.valid() || v.graph != unitGraph->id())
                    {
                        return {};
                    }
                    if (const auto it = coneMemo.find(v); it != coneMemo.end())
                    {
                        return it->second;
                    }
                    if (!coneVisiting.insert(v).second)
                    {
                        return ConeSensitivity{true, false, {}, {}};
                    }
                    ConeSensitivity sens;
                    if (clockInputValues.contains(v))
                    {
                        sens.intrinsicNeg = true;
                    }
                    if (const auto u2uIt = u2uPortByValue.find(v); u2uIt != u2uPortByValue.end())
                    {
                        const int64_t w = unitGraph->valueWidth(v);
                        std::vector<SliceKey> fullScalarSlice;
                        if (w > 0 && w <= 64 && !clockInputValues.contains(v) &&
                            addU2USliceKeys(v, 0, w - 1, fullScalarSlice))
                        {
                            sens.u2uSliceKeys.insert(fullScalarSlice.begin(), fullScalarSlice.end());
                        }
                        else if (!aliasedInputValues.contains(v) &&
                                 trackedInputs.contains({unit.instanceName, u2uIt->second}))
                        {
                            sens.trackedU2UPorts.insert(u2uIt->second);
                        }
                        else
                        {
                            sens.untrackedU2U = true;
                        }
                    }
                    const auto def = unitGraph->valueDef(v);
                    if (def.valid())
                    {
                        const auto op = unitGraph->getOperation(def);
                        const auto kind = op.kind();
                        auto mergeChild = [&](const ConeSensitivity &child)
                        {
                            sens.intrinsicNeg = sens.intrinsicNeg || child.intrinsicNeg;
                            sens.untrackedU2U = sens.untrackedU2U || child.untrackedU2U;
                            sens.trackedU2UPorts.insert(child.trackedU2UPorts.begin(), child.trackedU2UPorts.end());
                            sens.u2uSliceKeys.insert(child.u2uSliceKeys.begin(), child.u2uSliceKeys.end());
                        };
                        if (kind == OperationKind::kConstant)
                        {
                        }
                        else if (kind == OperationKind::kLatchReadPort)
                        {
                            sens.intrinsicNeg = true;
                        }
                        else if (kind == OperationKind::kRegisterReadPort)
                        {
                            const auto sym = getAttribute<std::string>(op, "regSymbol");
                            if (!sym)
                            {
                                sens.intrinsicNeg = true;
                            }
                            else if (const auto wIt = regWrites.find(*sym); wIt != regWrites.end())
                            {
                                for (const auto wId : wIt->second)
                                {
                                    if (!isWriteGuardedOrImpossibleOnNegedge(wId))
                                    {
                                        sens.intrinsicNeg = true;
                                        break;
                                    }
                                }
                            }
                        }
                        else if (kind == OperationKind::kMemoryReadPort)
                        {
                            for (const auto opnd : op.operands())
                            {
                                mergeChild(self(self, opnd));
                            }
                            const auto sym = getAttribute<std::string>(op, "memSymbol");
                            if (!sym)
                            {
                                sens.intrinsicNeg = true;
                            }
                            else if (const auto wIt = memWrites.find(*sym); wIt != memWrites.end())
                            {
                                for (const auto wId : wIt->second)
                                {
                                    if (!isWriteGuardedOrImpossibleOnNegedge(wId))
                                    {
                                        sens.intrinsicNeg = true;
                                        break;
                                    }
                                }
                            }
                        }
                        else if (kind == OperationKind::kSliceStatic && op.operands().size() == 1)
                        {
                            const ValueId src = unwrapSingleAssign(op.operands().front());
                            const auto lo = getAttribute<int64_t>(op, "sliceStart");
                            const auto hi = getAttribute<int64_t>(op, "sliceEnd");
                            std::vector<SliceKey> sliceVec;
                            if (u2uPortByValue.contains(src) && !clockInputValues.contains(src) &&
                                lo && hi && addU2USliceKeys(src, *lo, *hi, sliceVec))
                            {
                                sens.u2uSliceKeys.insert(sliceVec.begin(), sliceVec.end());
                            }
                            else
                            {
                                for (const auto opnd : op.operands())
                                {
                                    mergeChild(self(self, opnd));
                                }
                            }
                        }
                        else if (isEffectTransparentCombOp(kind) ||
                                 (kind == OperationKind::kSystemFunction &&
                                  !getAttribute<bool>(op, "hasSideEffects").value_or(false)))
                        {
                            for (const auto opnd : op.operands())
                            {
                                mergeChild(self(self, opnd));
                            }
                        }
                        else
                        {
                            sens.intrinsicNeg = true;
                        }
                    }
                    coneVisiting.erase(v);
                    coneMemo.emplace(v, sens);
                    return sens;
                };

                std::unordered_map<std::string, ValueId> outputValueByShimPort;
                for (const auto &port : unitGraph->outputPorts())
                {
                    outputValueByShimPort.emplace(shim.outputPortByGraphName.at(port.name), port.value);
                }

                // Output-less side-effecting ops (kSystemTask such as $fwrite/$finish/$fatal
                // and void kDpicCall host callbacks) have no SSA results and therefore are not
                // visited by backward output-cone traversal. Require every such steady-state op
                // to be impossible or guarded on negedge before enabling cross-cycle deferral.
                for (const auto opId : unitGraph->operations())
                {
                    const auto op = unitGraph->getOperation(opId);
                    const auto kind = op.kind();
                    const bool isSystemTask = (kind == OperationKind::kSystemTask);
                    const bool isVoidSideEffectDpi =
                        (kind == OperationKind::kDpicCall && op.results().empty() &&
                         getAttribute<bool>(op, "hasSideEffects").value_or(true));
                    if (!isSystemTask && !isVoidSideEffectDpi)
                    {
                        continue;
                    }
                    const std::string procKind = getAttribute<std::string>(op, "procKind").value_or(std::string{});
                    const bool hasTiming = getAttribute<bool>(op, "hasTiming").value_or(false);
                    if (procKind == "final" || (procKind == "initial" && !hasTiming))
                    {
                        continue;
                    }
                    const auto events = extractOpEvents(op);
                    if (!events.edges.empty())
                    {
                        if (!isWriteGuardedOrImpossibleOnNegedge(opId))
                        {
                            return plan;
                        }
                    }
                    else
                    {
                        const bool hasLeadingEnable =
                            isSystemTask || getAttribute<bool>(op, "hasEnable").value_or(false);
                        const auto opnds = op.operands();
                        if (!hasLeadingEnable || opnds.empty() ||
                            !isZeroWhenClockLow(opnds.front(), false))
                        {
                            return plan;
                        }
                    }
                }

                for (const bool internal : {false, true})
                {
                    internalDelivery = internal;
                    writeGuardedMemo.clear();
                    coneMemo.clear();
                    for (std::size_t edgeIdx = 0; edgeIdx < manifest.connections.size(); ++edgeIdx)
                    {
                        const auto &edge = manifest.connections[edgeIdx];
                        if (edge.driver.kind != DriverDesc::Kind::Unit || edge.driver.instanceName != unit.instanceName ||
                            (edge.kind == "unit_to_unit") != internalDelivery)
                        {
                            continue;
                        }
                        const auto outValIt = outputValueByShimPort.find(edge.driver.portName);
                        if (outValIt == outputValueByShimPort.end())
                        {
                            return plan;
                        }
                        const ConeSensitivity sens = analyzeCone(analyzeCone, outValIt->second);
                        if (edge.kind == "unit_to_top")
                        {
                            if (sens.intrinsicNeg || sens.untrackedU2U)
                            {
                                return plan;
                            }
                            uniqueSliceKeys.insert(sens.u2uSliceKeys.begin(), sens.u2uSliceKeys.end());
                            for (const auto &inPort : sens.trackedU2UPorts)
                            {
                                uniquePortGuards.insert({unit.instanceName, inPort});
                            }
                        }
                        else if (edge.kind == "unit_to_unit")
                        {
                            if (sens.anyChange())
                            {
                                negMutableEdges.insert(edgeIdx);
                            }
                        }
                    }
                }
            }

            plan.enabled = true;
            plan.clockTopPort = bestClock;
            plan.negMutableConnectionIndices.assign(negMutableEdges.begin(), negMutableEdges.end());
            plan.rawSliceGuardCount = uniqueSliceKeys.size();
            for (const auto &[edgeIdx, bitOffset, bitWidth] : uniqueSliceKeys)
            {
                const auto word = bitOffset / 64u;
                const auto mask = bitWidth == 64u ? UINT64_MAX : ((UINT64_C(1) << bitWidth) - 1u) << (bitOffset % 64u);
                const bool sameEdge = !plan.wordGuards.empty() && plan.wordGuards.back().edgeIdx == edgeIdx;
                if (sameEdge && plan.wordGuards.back().wordIndex == word)
                {
                    plan.wordGuards.back().mask |= mask;
                    continue;
                }
                const auto &edge = manifest.connections[edgeIdx];
                for (const auto &sink : edge.sinks)
                {
                    if (sink.kind == SinkDesc::Kind::Unit)
                    {
                        if (!sameEdge) ++plan.guardedEdges;
                        plan.wordGuards.push_back(DeferNegedgeWordGuard{
                            edgeIdx,
                            sink.instanceName,
                            sink.portName,
                            edge.driver.instanceName,
                            edge.driver.portName,
                            word,
                            mask,
                        });
                        break;
                    }
                }
            }
            for (const auto &[instName, portName] : uniquePortGuards)
            {
                const auto edgeIt = incomingEdgeByUnitPort.find({instName, portName});
                if (edgeIt == incomingEdgeByUnitPort.end())
                {
                    plan.enabled = false;
                    return plan;
                }
                const auto &edge = manifest.connections[edgeIt->second];
                plan.portGuards.push_back(DeferNegedgePortGuard{
                    instName,
                    portName,
                    edge.driver.instanceName,
                    edge.driver.portName,
                });
            }
            if (repcutSingleEvalFused && inputDirtyTracking)
            {
                std::unordered_set<std::string> negEdgeUnits;
                for (const std::size_t edgeIdx : plan.negMutableConnectionIndices)
                {
                    const auto &edge = manifest.connections[edgeIdx];
                    if (edge.driver.kind == DriverDesc::Kind::Unit)
                    {
                        negEdgeUnits.insert(edge.driver.instanceName);
                    }
                    for (const auto &sink : edge.sinks)
                    {
                        if (sink.kind == SinkDesc::Kind::Unit)
                        {
                            negEdgeUnits.insert(sink.instanceName);
                        }
                    }
                }
                for (const auto &unit : manifest.units)
                {
                    if (unit.phase != ManifestUnit::Phase::Normal ||
                        unit.trackedInputPorts.empty() ||
                        negEdgeUnits.contains(unit.instanceName))
                    {
                        continue;
                    }
                    const auto *unitGraph = design.findGraph(unit.moduleGraphName);
                    const auto shimIt = unitShimByInstance.find(unit.instanceName);
                    if (!unitGraph || shimIt == unitShimByInstance.end() || !unitGraph->inoutPorts().empty())
                    {
                        continue;
                    }
                    const std::array<const wolvrix::lib::grh::Graph *, 1> unitTop = {unitGraph};
                    if (reachableGraphsFromTops(design, unitTop).size() != 1u)
                    {
                        continue;
                    }
                    const auto &shim = shimIt->second;
                    std::unordered_map<ValueId, std::size_t, ValueIdHash> inputPortCount;
                    for (const auto &port : unitGraph->inputPorts())
                    {
                        ++inputPortCount[port.value];
                    }
                    std::string clockShimPort;
                    ValueId clockValue = ValueId::invalid();
                    bool clockPortUnique = true;
                    for (const auto &port : unitGraph->inputPorts())
                    {
                        const auto &shimPort = shim.inputPortByGraphName.at(port.name);
                        const auto edgeIt = incomingEdgeByUnitPort.find({unit.instanceName, shimPort});
                        if (edgeIt == incomingEdgeByUnitPort.end())
                        {
                            continue;
                        }
                        const auto &edge = manifest.connections[edgeIt->second];
                        if (edge.driver.kind == DriverDesc::Kind::Top && edge.driver.portName == bestClock)
                        {
                            if (clockValue.valid() || inputPortCount[port.value] != 1u ||
                                unitGraph->valueWidth(port.value) != 1 ||
                                unitGraph->valueIsOutput(port.value) ||
                                unitGraph->valueIsInout(port.value))
                            {
                                clockPortUnique = false;
                                break;
                            }
                            clockValue = port.value;
                            clockShimPort = shimPort;
                        }
                    }
                    if (!clockPortUnique || !clockValue.valid())
                    {
                        continue;
                    }
                    bool clockStrictlyPosedgeEvent = true;
                    const auto clockValueObj = unitGraph->getValue(clockValue);
                    for (const auto &user : clockValueObj.users())
                    {
                        const Operation uOp = unitGraph->getOperation(user.operation);
                        const auto events = extractOpEvents(uOp);
                        if (events.edges.empty())
                        {
                            clockStrictlyPosedgeEvent = false;
                            break;
                        }
                        const auto opnds = uOp.operands();
                        const std::size_t eventStart = opnds.size() - events.edges.size();
                        if (user.operandIndex < eventStart)
                        {
                            clockStrictlyPosedgeEvent = false;
                            break;
                        }
                        const std::size_t evIdx = user.operandIndex - eventStart;
                        if (evIdx >= events.edges.size() || events.edges[evIdx] != "posedge")
                        {
                            clockStrictlyPosedgeEvent = false;
                            break;
                        }
                    }
                    if (!clockStrictlyPosedgeEvent)
                    {
                        continue;
                    }
                    bool allOpsPosedgeOnly = true;
                    for (const auto opId : unitGraph->operations())
                    {
                        const Operation op = unitGraph->getOperation(opId);
                        const OperationKind kind = op.kind();
                        if (kind == OperationKind::kLatch ||
                            kind == OperationKind::kLatchReadPort ||
                            kind == OperationKind::kLatchWritePort ||
                            kind == OperationKind::kBehaviorStateGroup ||
                            kind == OperationKind::kInstance)
                        {
                            allOpsPosedgeOnly = false;
                            break;
                        }
                        const auto events = extractOpEvents(op);
                        for (const auto &edge : events.edges)
                        {
                            if (edge != "posedge")
                            {
                                allOpsPosedgeOnly = false;
                                break;
                            }
                        }
                        if (!allOpsPosedgeOnly)
                        {
                            break;
                        }
                        if ((kind == OperationKind::kRegisterWritePort ||
                             kind == OperationKind::kMemoryWritePort ||
                             kind == OperationKind::kMemoryFillPort) &&
                            events.edges.empty())
                        {
                            allOpsPosedgeOnly = false;
                            break;
                        }
                        const bool isSystemTask = (kind == OperationKind::kSystemTask);
                        const bool isVoidSideEffectDpi =
                            (kind == OperationKind::kDpicCall && op.results().empty() &&
                             getAttribute<bool>(op, "hasSideEffects").value_or(true));
                        if (isSystemTask || isVoidSideEffectDpi)
                        {
                            const std::string procKind =
                                getAttribute<std::string>(op, "procKind").value_or(std::string{});
                            const bool hasTiming = getAttribute<bool>(op, "hasTiming").value_or(false);
                            if (procKind == "final" || (procKind == "initial" && !hasTiming))
                            {
                                continue;
                            }
                            if (events.edges.empty())
                            {
                                allOpsPosedgeOnly = false;
                                break;
                            }
                        }
                    }
                    if (allOpsPosedgeOnly)
                    {
                        plan.singleEvalFusedClockShimPortByInstance.emplace(unit.instanceName, clockShimPort);
                    }
                }
            }
            return plan;
        }

        bool isManifestReceiverPullEligible(const PackageManifest &manifest,
                                            bool grhSim,
                                            bool repcutReceiverPull,
                                            bool inputDirtyTracking,
                                            bool repcutFuseLoadEpoch,
                                            bool repcutSkipEmptyUpdate,
                                            bool repcutInputSummary)
        {
            if (!grhSim || !repcutReceiverPull || !inputDirtyTracking ||
                !repcutFuseLoadEpoch || !repcutSkipEmptyUpdate || !repcutInputSummary)
            {
                return false;
            }
            std::unordered_map<std::string, std::unordered_set<std::string>> trackedInByUnit;
            std::unordered_map<std::string, std::unordered_set<std::string>> trackedOutByUnit;
            for (const auto &unit : manifest.units)
            {
                if (unit.phase == ManifestUnit::Phase::Early)
                {
                    return false;
                }
                auto &inSet = trackedInByUnit[unit.instanceName];
                for (const auto &p : unit.trackedInputPorts) inSet.insert(p);
                auto &outSet = trackedOutByUnit[unit.instanceName];
                for (const auto &p : unit.trackedOutputPorts) outSet.insert(p);
            }
            for (const auto &edge : manifest.connections)
            {
                if (edge.kind != "unit_to_unit")
                {
                    continue;
                }
                if (edge.publishPhase != ManifestEdge::PublishPhase::Final ||
                    edge.driver.kind != DriverDesc::Kind::Unit)
                {
                    return false;
                }
                const auto srcIt = trackedOutByUnit.find(edge.driver.instanceName);
                if (srcIt == trackedOutByUnit.end() || !srcIt->second.contains(edge.driver.portName))
                {
                    return false;
                }
                for (const auto &sink : edge.sinks)
                {
                    if (sink.kind != SinkDesc::Kind::Unit)
                    {
                        continue;
                    }
                    const auto dstIt = trackedInByUnit.find(sink.instanceName);
                    if (dstIt == trackedInByUnit.end() || !dstIt->second.contains(sink.portName))
                    {
                        return false;
                    }
                }
            }
            return true;
        }

        WrapperCode generatePartitionedWrapperCode(const PackageManifest &manifest,
                                                   bool grhSim,
                                                   bool inputDirtyTracking,
                                                   bool repcutFuseLoadEpoch = false,
                                                   bool repcutSkipEmptyUpdate = false,
                                                   bool repcutInputSummary = false,
                                                   bool repcutTscTiming = false,
                                                   const DeferNegedgePlan &deferNegedgePlan = {},
                                                   bool compactInputChanges = false,
                                                   bool repcutReceiverPull = false,
                                                   bool *outReceiverPullActive = nullptr,
                                                   bool emitPgoProbeHooks = false,
                                                   bool repcutBitmaskBoundary = false,
                                                   bool repcutRetainBroadcast = false)
        {
            const std::string simClass = grhSim ? "WolviRepCutGrhSimSim" : "WolviRepCutVerilatorSim";
            const std::string simStem = grhSim ? "wolvi_repcut_grhsim_sim" : "wolvi_repcut_verilator_sim";
            const std::string simGuard = grhSim ? "WOLVI_REPCUT_GRHSIM_SIM_H" : "WOLVI_REPCUT_VERILATOR_SIM_H";
            struct UnitInfo
            {
                std::string instanceName;
                std::string memberName;
                std::string modelType;
                std::unordered_map<std::string, CppSignalDesc> portDescByName;
                std::unordered_map<std::string, std::string> portCppMemberByName;
                std::unordered_map<std::string, std::size_t> inputIndexByName;
                std::unordered_map<std::string, std::size_t> outputIndexByName;
            };
            struct NamedSignal
            {
                std::string originalName;
                std::string memberName;
                CppSignalDesc desc;
            };
            struct PhaseMethodDef
            {
                std::string instanceName;
                std::string methodName;
                std::vector<std::string> modelTypes;
                std::string definition;
                ManifestUnit::Phase phase = ManifestUnit::Phase::Normal;
            };

            constexpr std::size_t kLoadChunkTargetBytes = 256u * 1024u;
            constexpr std::size_t kEvalChunkTargetBytes = 256u * 1024u;
            constexpr std::size_t kUpdateChunkTargetBytes = 128u * 1024u;
            const std::size_t inputChangeStride = compactInputChanges ? 1u : 64u;

            std::unordered_set<std::string> usedUnitIdentifiers;
            std::unordered_map<std::string, UnitInfo> unitInfoByInstance;
            for (const auto &unit : manifest.units)
            {
                const std::string ident = makeUniqueIdentifier(unit.instanceName, usedUnitIdentifiers);
                unitInfoByInstance.emplace(unit.instanceName,
                                           UnitInfo{
                                               unit.instanceName,
                                               "unit_" + ident + "_",
                                               grhSim && !unit.backendModelName.empty()
                                                   ? unit.backendModelName
                                                   : (grhSim ? "G" : "V") + unit.moduleName,
                                               {},
                                               {},
                                               {},
                                           });
                auto &unitInfo = unitInfoByInstance.at(unit.instanceName);
                for (const auto &port : unit.ports)
                {
                    unitInfo.portDescByName.emplace(port.name, cppSignalDesc(port.width, grhSim));
                    unitInfo.portCppMemberByName.emplace(port.name, verilatorPublicMemberName(port.name));
                }
                for (std::size_t i = 0; i < unit.trackedOutputPorts.size(); ++i)
                    unitInfo.outputIndexByName.emplace(unit.trackedOutputPorts[i], i);
                for (std::size_t i = 0; i < unit.trackedInputPorts.size(); ++i)
                {
                    unitInfo.inputIndexByName.emplace(unit.trackedInputPorts[i], i);
                }
            }

            std::unordered_map<std::string, std::size_t> timingIndexByInstance;
            timingIndexByInstance.reserve(manifest.units.size());
            std::vector<std::string> modelTypesInOrder;
            std::unordered_set<std::string> seenModelTypes;
            for (std::size_t i = 0; i < manifest.units.size(); ++i)
            {
                const auto &unit = manifest.units[i];
                timingIndexByInstance.emplace(unit.instanceName, i);
                const auto &unitInfo = unitInfoByInstance.at(unit.instanceName);
                if (seenModelTypes.insert(unitInfo.modelType).second)
                {
                    modelTypesInOrder.push_back(unitInfo.modelType);
                }
            }

            std::vector<std::string> evalOrder;
            evalOrder.reserve(manifest.serialEvalOrder.size());
            for (const auto &instanceName : manifest.serialEvalOrder)
            {
                const auto unitIt = std::find_if(
                    manifest.units.begin(),
                    manifest.units.end(),
                    [&](const ManifestUnit &unit) { return unit.instanceName == instanceName; });
                if (unitIt == manifest.units.end())
                {
                    continue;
                }
                if (unitInfoByInstance.find(instanceName) == unitInfoByInstance.end())
                {
                    continue;
                }
                evalOrder.push_back(instanceName);
            }

            std::unordered_set<std::string> usedTopInputIdentifiers;
            std::vector<NamedSignal> topInputs;
            std::unordered_map<std::string, NamedSignal> topInputByPort;
            for (const auto &port : manifest.topInputs)
            {
                NamedSignal signal{
                    port.name,
                    "top_in_" + makeUniqueIdentifier(port.name, usedTopInputIdentifiers) + "_",
                    cppSignalDesc(port.width, grhSim),
                };
                topInputByPort.emplace(port.name, signal);
                topInputs.push_back(std::move(signal));
            }

            std::unordered_set<std::string> usedTopOutputIdentifiers;
            std::vector<NamedSignal> topOutputs;
            std::unordered_map<std::string, NamedSignal> topOutputByPort;
            for (const auto &port : manifest.topOutputs)
            {
                NamedSignal signal{
                    port.name,
                    "top_out_" + makeUniqueIdentifier(port.name, usedTopOutputIdentifiers) + "_",
                    cppSignalDesc(port.width, grhSim),
                };
                topOutputByPort.emplace(port.name, signal);
                topOutputs.push_back(std::move(signal));
            }

            std::unordered_set<std::string> usedConstIdentifiers;
            std::vector<NamedSignal> constSignals;
            std::unordered_map<std::string, NamedSignal> constSignalByName;
            std::unordered_map<std::string, std::string> constLiteralBySignal;
            for (const auto &edge : manifest.connections)
            {
                if (edge.kind == "const_to_unit" &&
                    constSignalByName.find(edge.signal) == constSignalByName.end())
                {
                    NamedSignal signal{
                        edge.signal,
                        "const_" + makeUniqueIdentifier(edge.signal, usedConstIdentifiers) + "_",
                        cppSignalDesc(edge.width, grhSim),
                    };
                    constSignalByName.emplace(edge.signal, signal);
                    constSignals.push_back(std::move(signal));
                    constLiteralBySignal.emplace(edge.signal, edge.driver.constValue);
                }
            }

            auto emitAssign = [](std::ostream &out,
                                 std::string_view dstExpr,
                                 bool dstIsWide,
                                 std::size_t dstWordCount,
                                 std::string_view srcExpr,
                                 bool srcIsWide,
                                 std::size_t srcWordCount,
                                 int indentLevel,
                                 bool copyChangedValues = false,
                                 std::string_view changedHook = {})
            {
                const std::string indent(static_cast<std::size_t>(indentLevel * 2), ' ');
                if (dstIsWide && srcIsWide)
                {
                    const std::size_t words = std::min(dstWordCount, srcWordCount);
                    if (copyChangedValues && !changedHook.empty())
                    {
                        out << indent << "if (copy_tracked_wide_words_("
                            << dstExpr << ", " << srcExpr
                            << ", " << words << ")) "
                            << changedHook << ";\n";
                    }
                    else
                    {
                        out << indent << (copyChangedValues ? "copy_changed_wide_words_(" : "copy_wide_words_(")
                            << dstExpr << ", " << srcExpr
                            << ", " << words << ");\n";
                    }
                }
                else if (dstIsWide)
                {
                    out << indent << "copy_from_verilated_(" << dstExpr << ", " << srcExpr << ");\n";
                }
                else if (srcIsWide)
                {
                    out << indent << "copy_to_verilated_(" << dstExpr << ", " << srcExpr << ");\n";
                }
                else if (copyChangedValues && !changedHook.empty())
                {
                    out << indent << "if (" << dstExpr << " != " << srcExpr << ") { "
                        << dstExpr << " = " << srcExpr << "; " << changedHook << "; }\n";
                }
                else if (copyChangedValues)
                {
                    out << indent << "copy_changed_scalar_(" << dstExpr << ", " << srcExpr << ");\n";
                }
                else
                {
                    out << indent << dstExpr << " = " << srcExpr << ";\n";
                }
            };

            auto emitTopInputLoadsForUnitWithPrefix = [&](std::ostream &out,
                                                          const std::string &instanceName,
                                                          int indentLevel,
                                                          std::string_view memberPrefix)
            {
                const auto unitIt = unitInfoByInstance.find(instanceName);
                if (unitIt == unitInfoByInstance.end())
                {
                    return false;
                }
                const auto &unitInfo = unitIt->second;
                const std::string indent(static_cast<std::size_t>(indentLevel * 2), ' ');
                bool wroteAny = false;
                for (const auto &edge : manifest.connections)
                {
                    if (edge.driver.kind != DriverDesc::Kind::Top)
                    {
                        continue;
                    }
                    for (const auto &sink : edge.sinks)
                    {
                        if (sink.kind != SinkDesc::Kind::Unit || sink.instanceName != instanceName)
                        {
                            continue;
                        }

                        const auto topInputIt = topInputByPort.find(edge.driver.portName);
                        if (topInputIt == topInputByPort.end())
                        {
                            continue;
                        }
                        if (!wroteAny)
                        {
                            out << indent << "// top inputs for " << instanceName << "\n";
                            wroteAny = true;
                        }
                        const std::string srcMember =
                            std::string(memberPrefix) + topInputIt->second.memberName;
                        emitAssign(out,
                                   unitInfo.memberName + "->" + unitInfo.portCppMemberByName.at(sink.portName),
                                   unitInfo.portDescByName.at(sink.portName).isWide,
                                   unitInfo.portDescByName.at(sink.portName).wordCount,
                                   srcMember,
                                   topInputIt->second.desc.isWide,
                                   topInputIt->second.desc.wordCount,
                                   indentLevel);
                    }
                }
                return wroteAny;
            };

            auto emitTopInputLoadsForUnit = [&](std::ostream &out, const std::string &instanceName, int indentLevel)
            {
                return emitTopInputLoadsForUnitWithPrefix(out, instanceName, indentLevel, "");
            };

            auto emitConstLoadsForUnit = [&](std::ostream &out, const std::string &instanceName, int indentLevel)
            {
                const auto unitIt = unitInfoByInstance.find(instanceName);
                if (unitIt == unitInfoByInstance.end())
                {
                    return false;
                }
                const auto &unitInfo = unitIt->second;
                const std::string indent(static_cast<std::size_t>(indentLevel * 2), ' ');
                bool wroteAny = false;
                for (const auto &edge : manifest.connections)
                {
                    if (edge.kind != "const_to_unit")
                    {
                        continue;
                    }
                    const auto constIt = constSignalByName.find(edge.signal);
                    if (constIt == constSignalByName.end())
                    {
                        continue;
                    }
                    for (const auto &sink : edge.sinks)
                    {
                        if (sink.kind != SinkDesc::Kind::Unit || sink.instanceName != instanceName)
                        {
                            continue;
                        }
                        if (!wroteAny)
                        {
                            out << indent << "// const inputs for " << instanceName << "\n";
                            wroteAny = true;
                        }
                        emitAssign(out,
                                   unitInfo.memberName + "->" + unitInfo.portCppMemberByName.at(sink.portName),
                                   unitInfo.portDescByName.at(sink.portName).isWide,
                                   unitInfo.portDescByName.at(sink.portName).wordCount,
                                   constIt->second.memberName,
                                   constIt->second.desc.isWide,
                                   constIt->second.desc.wordCount,
                                   indentLevel);
                    }
                }
                return wroteAny;
            };

            const bool receiverPullActive = isManifestReceiverPullEligible(
                manifest,
                grhSim,
                repcutReceiverPull,
                inputDirtyTracking,
                repcutFuseLoadEpoch,
                repcutSkipEmptyUpdate,
                repcutInputSummary);
            const bool bitmaskBoundaryActive = receiverPullActive && repcutBitmaskBoundary;
            const bool retainBroadcast = repcutRetainBroadcast && repcutFuseLoadEpoch &&
                                         bitmaskBoundaryActive && !emitPgoProbeHooks;

            auto emitUnitUpdatesForUnit = [&](std::ostream &out,
                                              const std::string &instanceName,
                                              ManifestEdge::PublishPhase publishPhase,
                                              int indentLevel,
                                              bool includeUnitEdges = true,
                                              bool includeTopOutputs = true,
                                              bool *hasUntrackedUnitUpdates = nullptr)
            {
                const auto unitIt = unitInfoByInstance.find(instanceName);
                if (unitIt == unitInfoByInstance.end())
                {
                    return false;
                }
                const auto &unitInfo = unitIt->second;
                const std::string indent(static_cast<std::size_t>(indentLevel * 2), ' ');
                bool wroteAny = false;
                for (const auto &edge : manifest.connections)
                {
                    if (edge.driver.kind != DriverDesc::Kind::Unit || edge.driver.instanceName != instanceName)
                    {
                        continue;
                    }
                    if (edge.publishPhase != publishPhase)
                    {
                        continue;
                    }
                    const std::string srcExpr =
                        unitInfo.memberName + "->" + unitInfo.portCppMemberByName.at(edge.driver.portName);
                    if (edge.kind == "unit_to_unit")
                    {
                        if (!includeUnitEdges)
                        {
                            continue;
                        }
                        const auto output = unitInfo.outputIndexByName.find(edge.driver.portName);
                        const bool gated = output != unitInfo.outputIndexByName.end();
                        if (!gated && hasUntrackedUnitUpdates != nullptr)
                        {
                            *hasUntrackedUnitUpdates = true;
                        }
                        std::string change;
                        if (gated)
                        {
                            if (bitmaskBoundaryActive)
                            {
                                const std::size_t outW = output->second / 64u;
                                const std::uint64_t outBit = UINT64_C(1) << (output->second % 64u);
                                out << indent << "if ((" << unitInfo.memberName << "->output_change_words_["
                                    << outW << "u] & UINT64_C(" << outBit << ")) != UINT64_C(0)) {\n";
                            }
                            else
                            {
                                change = unitInfo.memberName + "->output_changes_[" + std::to_string(output->second) + "u]";
                                out << indent << "if (" << change << ") {\n";
                            }
                        }
                        for (const auto &sink : edge.sinks)
                        {
                            if (sink.kind != SinkDesc::Kind::Unit)
                            {
                                continue;
                            }
                            const auto sinkUnitIt = unitInfoByInstance.find(sink.instanceName);
                            if (sinkUnitIt == unitInfoByInstance.end())
                            {
                                continue;
                            }
                            const auto &sinkUnitInfo = sinkUnitIt->second;
                            if (!wroteAny)
                            {
                                out << indent << "// updates from " << instanceName << "\n";
                                wroteAny = true;
                            }
                            std::string changedHook;
                            if (inputDirtyTracking)
                            {
                                const auto inputIndexIt = sinkUnitInfo.inputIndexByName.find(sink.portName);
                                if (inputIndexIt != sinkUnitInfo.inputIndexByName.end())
                                {
                                    if (bitmaskBoundaryActive)
                                    {
                                        const std::size_t inW = inputIndexIt->second / 64u;
                                        const std::uint64_t inBit = UINT64_C(1) << (inputIndexIt->second % 64u);
                                        changedHook = sinkUnitInfo.memberName + "->input_change_words_[" +
                                                      std::to_string(inW) + "u] |= UINT64_C(" +
                                                      std::to_string(inBit) + ")";
                                    }
                                    else
                                    {
                                        const std::string slotOffset =
                                            std::to_string(inputIndexIt->second * inputChangeStride) + "u";
                                        changedHook = sinkUnitInfo.memberName + "->input_changes_[" + slotOffset + "] = 1";
                                    }
                                }
                            }
                            const auto &sinkDesc = sinkUnitInfo.portDescByName.at(sink.portName);
                            const auto &srcDesc = unitInfo.portDescByName.at(edge.driver.portName);
                            const auto dst = sinkUnitInfo.memberName + "->" +
                                             sinkUnitInfo.portCppMemberByName.at(sink.portName);
                            if (gated)
                            {
                                // Only the initial synchronization may inspect an independently initialized receiver.
                                if (!changedHook.empty())
                                {
                                    if (bitmaskBoundaryActive)
                                    {
                                        out << indent << "  if (!" << unitInfo.memberName
                                            << "->output_changes_first_eval_ || " << dst << " != " << srcExpr
                                            << ") " << changedHook << ";\n";
                                    }
                                    else
                                    {
                                        out << indent << "  if (" << change << " != 2 || " << dst << " != " << srcExpr
                                            << ") " << changedHook << ";\n";
                                    }
                                }
                                out << indent << "  " << dst << " = " << srcExpr << ";\n";
                                continue;
                            }
                            emitAssign(out,
                                       dst,
                                       sinkDesc.isWide,
                                       sinkDesc.wordCount,
                                       srcExpr,
                                       srcDesc.isWide,
                                       srcDesc.wordCount,
                                       indentLevel,
                                       grhSim,
                                       changedHook);
                        }
                        if (gated) out << indent << "}\n";
                    }
                    else if (edge.kind == "unit_to_top")
                    {
                        if (!includeTopOutputs)
                        {
                            continue;
                        }
                        for (const auto &sink : edge.sinks)
                        {
                            if (sink.kind != SinkDesc::Kind::Top)
                            {
                                continue;
                            }
                            const auto topOutputIt = topOutputByPort.find(sink.portName);
                            if (topOutputIt == topOutputByPort.end())
                            {
                                continue;
                            }
                            if (!wroteAny)
                            {
                                out << indent << "// updates from " << instanceName << "\n";
                                wroteAny = true;
                            }
                            emitAssign(out,
                                       topOutputIt->second.memberName,
                                       topOutputIt->second.desc.isWide,
                                       topOutputIt->second.desc.wordCount,
                                       srcExpr,
                                       unitInfo.portDescByName.at(edge.driver.portName).isWide,
                                       unitInfo.portDescByName.at(edge.driver.portName).wordCount,
                                       indentLevel);
                        }
                    }
                }
                return wroteAny;
            };

            std::unordered_map<std::string, ManifestUnit::Phase> phaseByInstance;
            phaseByInstance.reserve(manifest.units.size());
            for (const auto &unit : manifest.units)
            {
                phaseByInstance.emplace(unit.instanceName, unit.phase);
            }
            bool earlyUpdateTouchesEarly = false;
            bool earlyUpdateTouchesNormal = false;
            bool finalUpdateTouchesEarly = false;
            bool finalUpdateTouchesNormal = false;
            if (repcutInputSummary && inputDirtyTracking)
            {
                for (const auto &edge : manifest.connections)
                {
                    if (edge.kind != "unit_to_unit")
                    {
                        continue;
                    }
                    for (const auto &sink : edge.sinks)
                    {
                        if (sink.kind != SinkDesc::Kind::Unit)
                        {
                            continue;
                        }
                        const auto sinkUnitIt = unitInfoByInstance.find(sink.instanceName);
                        const auto sinkPhaseIt = phaseByInstance.find(sink.instanceName);
                        if (sinkUnitIt == unitInfoByInstance.end() || sinkPhaseIt == phaseByInstance.end())
                        {
                            continue;
                        }
                        if (sinkUnitIt->second.inputIndexByName.find(sink.portName) ==
                            sinkUnitIt->second.inputIndexByName.end())
                        {
                            continue;
                        }
                        if (edge.publishPhase == ManifestEdge::PublishPhase::EarlyEffect)
                        {
                            if (sinkPhaseIt->second == ManifestUnit::Phase::Early)
                            {
                                earlyUpdateTouchesEarly = true;
                            }
                            else
                            {
                                earlyUpdateTouchesNormal = true;
                            }
                        }
                        else if (edge.publishPhase == ManifestEdge::PublishPhase::Final)
                        {
                            if (sinkPhaseIt->second == ManifestUnit::Phase::Early)
                            {
                                finalUpdateTouchesEarly = true;
                            }
                            else
                            {
                                finalUpdateTouchesNormal = true;
                            }
                        }
                    }
                }
            }

            std::ostringstream earlyTopOutputsBody;
            std::ostringstream finalTopOutputsBody;
            bool hasEarlyTopOutputs = false;
            bool hasFinalTopOutputs = false;
            bool hasAnyUntrackedEarlyUpdates = false;
            bool hasAnyUntrackedFinalUpdates = false;
            std::vector<std::string> earlyUnitsWithEarlyUpdates;
            std::vector<std::string> earlyUnitsWithFinalUpdates;
            if (repcutSkipEmptyUpdate)
            {
                for (const auto &instanceName : evalOrder)
                {
                    if (emitUnitUpdatesForUnit(earlyTopOutputsBody,
                                               instanceName,
                                               ManifestEdge::PublishPhase::EarlyEffect,
                                               1,
                                               false,
                                               true))
                    {
                        hasEarlyTopOutputs = true;
                    }
                    if (emitUnitUpdatesForUnit(finalTopOutputsBody,
                                               instanceName,
                                               ManifestEdge::PublishPhase::Final,
                                               1,
                                               false,
                                               true))
                    {
                        hasFinalTopOutputs = true;
                    }
                }
            }

            const bool fastTscTiming = grhSim && repcutTscTiming;
            const auto clockNowExpr = [&]() -> std::string
            {
                return fastTscTiming ? "read_fast_tick_()" : "WolviClock::now()";
            };
            const auto clockElapsedExpr = [&](std::string_view beginVar, std::string_view endVar) -> std::string
            {
                return std::string(fastTscTiming ? "elapsed_ticks_(" : "elapsed_ns_(") +
                       std::string(beginVar) + ", " + std::string(endVar) + ")";
            };

            const bool deferNegedgeCandidate =
                grhSim && deferNegedgePlan.enabled && repcutFuseLoadEpoch &&
                repcutSkipEmptyUpdate && repcutInputSummary &&
                topInputByPort.find(deferNegedgePlan.clockTopPort) != topInputByPort.end();
            std::unordered_map<std::string, std::size_t> evalOrderIndexByInstance;
            for (std::size_t idx = 0; idx < evalOrder.size(); ++idx)
            {
                evalOrderIndexByInstance.emplace(evalOrder[idx], idx);
            }
            struct NegEdgeRuntimeDesc
            {
                std::size_t edgeIndex = 0;
                std::size_t senderEvalIndex = 0;
                std::string senderInstance;
                std::string senderPort;
                std::size_t senderTrackedOutIdx = 0;
                std::string stagingMemberName;
                CppSignalDesc stagingDesc;
            };
            std::vector<NegEdgeRuntimeDesc> negEdgeDescs;
            std::unordered_map<std::string, std::vector<std::size_t>> outgoingNegEdgesByInstance;
            std::unordered_map<std::string, std::vector<std::pair<std::size_t, std::string>>> incomingNegEdgesByInstance;
            if (deferNegedgeCandidate)
            {
                negEdgeDescs.reserve(deferNegedgePlan.negMutableConnectionIndices.size());
                for (std::size_t ord = 0; ord < deferNegedgePlan.negMutableConnectionIndices.size(); ++ord)
                {
                    const std::size_t connIdx = deferNegedgePlan.negMutableConnectionIndices[ord];
                    const auto &edge = manifest.connections.at(connIdx);
                    const auto &srcUnitInfo = unitInfoByInstance.at(edge.driver.instanceName);
                    const std::size_t outIdx = srcUnitInfo.outputIndexByName.at(edge.driver.portName);
                    const std::size_t senderEvalIdx = evalOrderIndexByInstance.at(edge.driver.instanceName);
                    NegEdgeRuntimeDesc desc{
                        connIdx,
                        senderEvalIdx,
                        edge.driver.instanceName,
                        edge.driver.portName,
                        outIdx,
                        "neg_edge_val_" + std::to_string(ord) + "_",
                        srcUnitInfo.portDescByName.at(edge.driver.portName),
                    };
                    outgoingNegEdgesByInstance[edge.driver.instanceName].push_back(ord);
                    for (const auto &sink : edge.sinks)
                    {
                        if (sink.kind == SinkDesc::Kind::Unit)
                        {
                            incomingNegEdgesByInstance[sink.instanceName].emplace_back(ord, sink.portName);
                        }
                    }
                    negEdgeDescs.push_back(std::move(desc));
                }
            }

            std::unordered_set<std::string> usedMethodIdentifiers;
            if (outReceiverPullActive != nullptr)
            {
                *outReceiverPullActive = receiverPullActive;
            }

            struct PublishedPortDesc
            {
                std::string portName;
                std::string fieldName;
                std::size_t outIdx = 0;
                CppSignalDesc desc;
            };
            struct PublisherUnitDesc
            {
                std::string instanceName;
                std::string structName;
                std::string bankMemberName;
                std::string publishMethodName;
                std::size_t trackedOutputCount = 0;
                std::vector<PublishedPortDesc> ports;
            };
            struct IncomingPullItem
            {
                std::size_t srcOutIdx = 0;
                std::string srcFieldName;
                std::string dstCppMember;
                std::size_t dstInIdx = 0;
            };
            struct IncomingPullSenderGroup
            {
                std::string srcInstance;
                std::vector<IncomingPullItem> items;
            };
            struct ReceiverUnitPullDesc
            {
                std::string instanceName;
                std::string pullMethodName;
                std::string pullFirstEvalMethodName;
                std::vector<IncomingPullSenderGroup> senderGroups;
            };

            std::vector<PublisherUnitDesc> publisherUnits;
            std::unordered_map<std::string, std::size_t> publisherIndexByInstance;
            std::unordered_map<std::string, ReceiverUnitPullDesc> receiverPullByInstance;
            if (receiverPullActive)
            {
                std::unordered_set<std::string> usedPubStructNames;
                std::unordered_set<std::string> usedPubMemberNames;
                std::unordered_map<std::string, std::size_t> trackedOutCountByInstance;
                for (const auto &unit : manifest.units)
                {
                    trackedOutCountByInstance.emplace(unit.instanceName, unit.trackedOutputPorts.size());
                }
                std::unordered_map<std::string, std::vector<std::string>> pubPortsByInstance;
                std::unordered_map<std::string, std::unordered_set<std::string>> seenPubPortsByInstance;
                std::unordered_map<std::string, std::unordered_map<std::string, std::vector<IncomingPullItem>>>
                    rawPullByDstAndSrc;

                for (const auto &edge : manifest.connections)
                {
                    if (edge.kind != "unit_to_unit")
                    {
                        continue;
                    }
                    const auto &srcInfo = unitInfoByInstance.at(edge.driver.instanceName);
                    const std::size_t srcOutIdx = srcInfo.outputIndexByName.at(edge.driver.portName);
                    const std::string &srcFieldName = srcInfo.portCppMemberByName.at(edge.driver.portName);
                    if (seenPubPortsByInstance[edge.driver.instanceName].insert(edge.driver.portName).second)
                    {
                        pubPortsByInstance[edge.driver.instanceName].push_back(edge.driver.portName);
                    }
                    for (const auto &sink : edge.sinks)
                    {
                        if (sink.kind != SinkDesc::Kind::Unit)
                        {
                            continue;
                        }
                        const auto &dstInfo = unitInfoByInstance.at(sink.instanceName);
                        rawPullByDstAndSrc[sink.instanceName][edge.driver.instanceName].push_back(IncomingPullItem{
                            srcOutIdx,
                            srcFieldName,
                            dstInfo.portCppMemberByName.at(sink.portName),
                            dstInfo.inputIndexByName.at(sink.portName),
                        });
                    }
                }

                for (const auto &instanceName : evalOrder)
                {
                    const auto pubIt = pubPortsByInstance.find(instanceName);
                    if (pubIt != pubPortsByInstance.end() && !pubIt->second.empty())
                    {
                        const auto &uInfo = unitInfoByInstance.at(instanceName);
                        PublisherUnitDesc pubDesc;
                        pubDesc.instanceName = instanceName;
                        pubDesc.structName =
                            makeUniqueIdentifier("PubOut_" + instanceName, usedPubStructNames) + "_";
                        pubDesc.bankMemberName =
                            makeUniqueIdentifier("pub_" + instanceName, usedPubMemberNames) + "_";
                        pubDesc.publishMethodName =
                            makeUniqueIdentifier("publish_outputs_" + instanceName, usedMethodIdentifiers) + "_";
                        pubDesc.trackedOutputCount = trackedOutCountByInstance.at(instanceName);
                        pubDesc.ports.reserve(pubIt->second.size());
                        for (const auto &pName : pubIt->second)
                        {
                            pubDesc.ports.push_back(PublishedPortDesc{
                                pName,
                                uInfo.portCppMemberByName.at(pName),
                                uInfo.outputIndexByName.at(pName),
                                uInfo.portDescByName.at(pName),
                            });
                        }
                        publisherIndexByInstance.emplace(instanceName, publisherUnits.size());
                        publisherUnits.push_back(std::move(pubDesc));
                    }

                    const auto pullIt = rawPullByDstAndSrc.find(instanceName);
                    if (pullIt != rawPullByDstAndSrc.end() && !pullIt->second.empty())
                    {
                        ReceiverUnitPullDesc pullDesc;
                        pullDesc.instanceName = instanceName;
                        pullDesc.pullMethodName =
                            makeUniqueIdentifier("run_pull_" + instanceName, usedMethodIdentifiers) + "_";
                        if (bitmaskBoundaryActive)
                        {
                            pullDesc.pullFirstEvalMethodName =
                                makeUniqueIdentifier("run_pull_first_eval_" + instanceName, usedMethodIdentifiers) + "_";
                        }
                        for (const auto &srcInstance : evalOrder)
                        {
                            const auto grpIt = pullIt->second.find(srcInstance);
                            if (grpIt != pullIt->second.end() && !grpIt->second.empty())
                            {
                                pullDesc.senderGroups.push_back(IncomingPullSenderGroup{
                                    srcInstance,
                                    grpIt->second,
                                });
                            }
                        }
                        receiverPullByInstance.emplace(instanceName, std::move(pullDesc));
                    }
                }
            }

            const std::size_t pubSenderMaskWords =
                std::max<std::size_t>(1u, (publisherUnits.size() + 63u) / 64u);

            std::vector<PhaseMethodDef> loadMethods;
            std::vector<PhaseMethodDef> evalMethods;
            std::vector<PhaseMethodDef> fusedEvalMethods;
            std::vector<PhaseMethodDef> updateMethods;
            loadMethods.reserve(evalOrder.size());
            evalMethods.reserve(evalOrder.size());
            fusedEvalMethods.reserve(evalOrder.size());
            updateMethods.reserve(evalOrder.size());
            for (const auto &instanceName : evalOrder)
            {
                const auto unitIt = unitInfoByInstance.find(instanceName);
                if (unitIt == unitInfoByInstance.end())
                {
                    continue;
                }
                const auto timingIndexIt = timingIndexByInstance.find(instanceName);
                if (timingIndexIt == timingIndexByInstance.end())
                {
                    throw std::runtime_error("Missing timing index for unit " + instanceName);
                }
                const auto &unitInfo = unitIt->second;
                const auto manifestUnitIt = std::find_if(
                    manifest.units.begin(),
                    manifest.units.end(),
                    [&](const ManifestUnit &unit) { return unit.instanceName == instanceName; });
                if (manifestUnitIt == manifest.units.end())
                {
                    throw std::runtime_error("Missing manifest unit " + instanceName);
                }
                const ManifestUnit::Phase unitPhase = manifestUnitIt->phase;

                if (!repcutFuseLoadEpoch)
                {
                    std::ostringstream body;
                    if (emitTopInputLoadsForUnit(body, instanceName, 1))
                    {
                        const std::string methodName =
                            makeUniqueIdentifier("run_load_" + instanceName, usedMethodIdentifiers) + "_";
                        std::ostringstream method;
                        method << "void " + simClass + "::" << methodName << "(std::size_t workerIndex) {\n";
                        method << "  (void)workerIndex;\n";
                        method << "  PartTimingStats* partTimingStats = &part_timing_stats_["
                               << timingIndexIt->second << "];\n";
                        method << "  const auto inputApplyBegin = " << clockNowExpr() << ";\n";
                        method << body.str();
                        method << "  const auto inputApplyEnd = " << clockNowExpr() << ";\n";
                        method << "  partTimingStats->input_apply_ns += "
                               << clockElapsedExpr("inputApplyBegin", "inputApplyEnd") << ";\n";
                        method << "  partTimingStats->total_ns += "
                               << clockElapsedExpr("inputApplyBegin", "inputApplyEnd") << ";\n";
                        method << "}\n";
                        loadMethods.push_back(PhaseMethodDef{
                            instanceName,
                            methodName,
                            {unitInfo.modelType},
                            method.str(),
                            unitPhase,
                        });
                    }
                }

                std::ostringstream unitEarlyUpdateBody;
                bool unitHasUntrackedEarly = false;
                const bool unitHasEarlyUpdateMethod = repcutSkipEmptyUpdate &&
                    unitPhase == ManifestUnit::Phase::Early &&
                    emitUnitUpdatesForUnit(unitEarlyUpdateBody,
                                           instanceName,
                                           ManifestEdge::PublishPhase::EarlyEffect,
                                           1,
                                           true,
                                           false,
                                           &unitHasUntrackedEarly);
                if (unitHasUntrackedEarly)
                {
                    hasAnyUntrackedEarlyUpdates = true;
                }
                if (repcutSkipEmptyUpdate && unitPhase == ManifestUnit::Phase::Early && unitHasEarlyUpdateMethod)
                {
                    earlyUnitsWithEarlyUpdates.push_back(unitInfo.memberName);
                }

                std::ostringstream unitFinalUpdateBody;
                bool unitHasUntrackedFinal = false;
                const bool unitHasFinalUpdateMethod = repcutSkipEmptyUpdate &&
                    emitUnitUpdatesForUnit(unitFinalUpdateBody,
                                           instanceName,
                                           ManifestEdge::PublishPhase::Final,
                                           1,
                                           true,
                                           false,
                                           &unitHasUntrackedFinal);
                if (unitHasUntrackedFinal)
                {
                    hasAnyUntrackedFinalUpdates = true;
                }
                if (repcutSkipEmptyUpdate && unitPhase == ManifestUnit::Phase::Early && unitHasFinalUpdateMethod)
                {
                    earlyUnitsWithFinalUpdates.push_back(unitInfo.memberName);
                }

                const auto pubIdxIt = publisherIndexByInstance.find(instanceName);
                const PublisherUnitDesc *unitPublisherDesc =
                    pubIdxIt != publisherIndexByInstance.end() ? &publisherUnits[pubIdxIt->second] : nullptr;
                const auto pullDescIt = receiverPullByInstance.find(instanceName);
                const ReceiverUnitPullDesc *unitPullDesc =
                    pullDescIt != receiverPullByInstance.end() ? &pullDescIt->second : nullptr;

                std::string unitPullPublishHelperDefs;
                if (receiverPullActive && (unitPullDesc != nullptr || unitPublisherDesc != nullptr))
                {
                    std::ostringstream helperOut;
                    if (unitPullDesc != nullptr)
                    {
                        if (bitmaskBoundaryActive)
                        {
                            const std::size_t receiverInWords =
                                std::max<std::size_t>(1u, (unitInfo.inputIndexByName.size() + 63u) / 64u);
                            helperOut << "bool " + simClass + "::" << unitPullDesc->pullFirstEvalMethodName
                                      << "(std::size_t pullBank) noexcept {\n"
                                      << "  std::array<std::uint64_t, " << receiverInWords << "> in_chg{};\n"
                                      << "  bool dirty = false;\n";
                            for (const auto &grp : unitPullDesc->senderGroups)
                            {
                                const std::size_t pubIdx = publisherIndexByInstance.at(grp.srcInstance);
                                const auto &srcPub = publisherUnits[pubIdx];
                                const std::size_t sw = pubIdx / 64u;
                                const std::uint64_t sBitMask = UINT64_C(1) << (pubIdx % 64u);
                                std::map<std::size_t, std::vector<const IncomingPullItem *>> itemsBySrcOut;
                                for (const auto &item : grp.items)
                                {
                                    itemsBySrcOut[item.srcOutIdx].push_back(&item);
                                }
                                helperOut << "  if ((active_pull_sender_mask_[" << sw << "u] & UINT64_C("
                                          << sBitMask << ")) != UINT64_C(0)) {\n"
                                          << "    const auto& pub = " << srcPub.bankMemberName << "[pullBank];\n";
                                for (const auto &[srcOutIdx, itemList] : itemsBySrcOut)
                                {
                                    const std::size_t ow = srcOutIdx / 64u;
                                    const std::uint64_t oBit = UINT64_C(1) << (srcOutIdx % 64u);
                                    const std::string srcExpr = "pub." + itemList.front()->srcFieldName;
                                    helperOut << "    if ((pub.output_change_words[" << ow << "u] & UINT64_C("
                                              << oBit << ")) != UINT64_C(0)) {\n";
                                    for (const auto *item : itemList)
                                    {
                                        const std::string dstExpr = unitInfo.memberName + "->" + item->dstCppMember;
                                        const std::size_t dw = item->dstInIdx / 64u;
                                        const std::uint64_t dBit = UINT64_C(1) << (item->dstInIdx % 64u);
                                        helperOut << "      if (!pub.is_first_eval || " << dstExpr << " != " << srcExpr << ") {\n"
                                                  << "        in_chg[" << dw << "u] |= UINT64_C(" << dBit << ");\n"
                                                  << "        dirty = true;\n"
                                                  << "      }\n"
                                                  << "      " << dstExpr << " = " << srcExpr << ";\n";
                                    }
                                    helperOut << "    }\n";
                                }
                                helperOut << "  }\n";
                            }
                            helperOut << "  if (dirty) {\n"
                                      << "    " << unitInfo.memberName << "->input_change_words_ = in_chg;\n"
                                      << "    return true;\n"
                                      << "  }\n"
                                      << "  return false;\n"
                                      << "}\n\n";
                        }

                        helperOut << "bool " + simClass + "::" << unitPullDesc->pullMethodName
                                  << "(std::size_t pullBank) noexcept {\n";
                        if (bitmaskBoundaryActive)
                        {
                            const std::size_t receiverInWords =
                                std::max<std::size_t>(1u, (unitInfo.inputIndexByName.size() + 63u) / 64u);
                            helperOut << "  if (active_pull_has_first_eval_) [[unlikely]] {\n"
                                      << "    return " << unitPullDesc->pullFirstEvalMethodName << "(pullBank);\n"
                                      << "  }\n"
                                      << "  std::array<std::uint64_t, " << receiverInWords << "> in_chg{};\n"
                                      << "  bool dirty = false;\n";
                            struct SenderWordBucket
                            {
                                std::uint64_t senderMask = UINT64_C(0);
                                std::vector<std::pair<unsigned, const IncomingPullSenderGroup *>> senders;
                            };
                            std::vector<SenderWordBucket> senderBuckets(pubSenderMaskWords);
                            for (const auto &grp : unitPullDesc->senderGroups)
                            {
                                const std::size_t pubIdx = publisherIndexByInstance.at(grp.srcInstance);
                                const std::size_t sw = pubIdx / 64u;
                                const unsigned sBit = static_cast<unsigned>(pubIdx % 64u);
                                senderBuckets[sw].senderMask |= (UINT64_C(1) << sBit);
                                senderBuckets[sw].senders.emplace_back(sBit, &grp);
                            }
                            const auto emitPortAssignments = [&](const std::vector<const IncomingPullItem *> &itemList,
                                                                 const std::string &srcExpr,
                                                                 const std::string &pIndent)
                            {
                                for (const auto *item : itemList)
                                {
                                    const std::string dstExpr = unitInfo.memberName + "->" + item->dstCppMember;
                                    const std::size_t dw = item->dstInIdx / 64u;
                                    const std::uint64_t dBit = UINT64_C(1) << (item->dstInIdx % 64u);
                                    helperOut << pIndent << dstExpr << " = " << srcExpr << ";\n"
                                              << pIndent << "in_chg[" << dw << "u] |= UINT64_C(" << dBit << ");\n";
                                }
                            };
                            const auto emitOneSenderPull = [&](const IncomingPullSenderGroup &grp, const std::string &sIndent)
                            {
                                const auto &srcPub = publisherUnits[publisherIndexByInstance.at(grp.srcInstance)];
                                const std::size_t srcOutWords =
                                    std::max<std::size_t>(1u, (srcPub.trackedOutputCount + 63u) / 64u);
                                std::map<std::size_t, std::vector<const IncomingPullItem *>> itemsBySrcOut;
                                std::vector<std::uint64_t> subOutMasks(srcOutWords, UINT64_C(0));
                                for (const auto &item : grp.items)
                                {
                                    itemsBySrcOut[item.srcOutIdx].push_back(&item);
                                    subOutMasks[item.srcOutIdx / 64u] |= (UINT64_C(1) << (item.srcOutIdx % 64u));
                                }
                                helperOut << sIndent << "const auto& pub = " << srcPub.bankMemberName << "[pullBank];\n";
                                for (std::size_t ow = 0; ow < srcOutWords; ++ow)
                                {
                                    if (subOutMasks[ow] == UINT64_C(0)) continue;
                                    std::vector<std::pair<unsigned, const std::vector<const IncomingPullItem *> *>> wordEntries;
                                    for (const auto &[srcOutIdx, itemList] : itemsBySrcOut)
                                    {
                                        if (srcOutIdx / 64u == ow)
                                        {
                                            wordEntries.emplace_back(static_cast<unsigned>(srcOutIdx % 64u), &itemList);
                                        }
                                    }
                                    if (wordEntries.size() == 1u)
                                    {
                                        const auto &[bitIdx, itemListPtr] = wordEntries.front();
                                        const std::uint64_t oBit = UINT64_C(1) << bitIdx;
                                        const std::string srcExpr = "pub." + itemListPtr->front()->srcFieldName;
                                        helperOut << sIndent << "if ((pub.output_change_words[" << ow << "u] & UINT64_C("
                                                  << oBit << ")) != UINT64_C(0)) {\n";
                                        emitPortAssignments(*itemListPtr, srcExpr, sIndent + "  ");
                                        helperOut << sIndent << "  dirty = true;\n"
                                                  << sIndent << "}\n";
                                        continue;
                                    }
                                    helperOut << sIndent << "if (const std::uint64_t m_" << ow
                                              << " = pub.output_change_words[" << ow << "u] & UINT64_C("
                                              << subOutMasks[ow] << "); m_" << ow << " != UINT64_C(0)) {\n";
                                    if (wordEntries.size() < 6u)
                                    {
                                        for (const auto &[bitIdx, itemListPtr] : wordEntries)
                                        {
                                            const std::uint64_t oBit = UINT64_C(1) << bitIdx;
                                            const std::string srcExpr = "pub." + itemListPtr->front()->srcFieldName;
                                            helperOut << sIndent << "  if ((m_" << ow << " & UINT64_C(" << oBit
                                                      << ")) != UINT64_C(0)) {\n";
                                            emitPortAssignments(*itemListPtr, srcExpr, sIndent + "    ");
                                            helperOut << sIndent << "  }\n";
                                        }
                                    }
                                    else
                                    {
                                        constexpr std::size_t kPortChunkSize = 4u;
                                        for (std::size_t cStart = 0; cStart < wordEntries.size(); cStart += kPortChunkSize)
                                        {
                                            const std::size_t cEnd = std::min(wordEntries.size(), cStart + kPortChunkSize);
                                            if (cEnd - cStart == 1u)
                                            {
                                                const auto &[bitIdx, itemListPtr] = wordEntries[cStart];
                                                const std::uint64_t oBit = UINT64_C(1) << bitIdx;
                                                const std::string srcExpr = "pub." + itemListPtr->front()->srcFieldName;
                                                helperOut << sIndent << "  if ((m_" << ow << " & UINT64_C(" << oBit
                                                          << ")) != UINT64_C(0)) {\n";
                                                emitPortAssignments(*itemListPtr, srcExpr, sIndent + "    ");
                                                helperOut << sIndent << "  }\n";
                                                continue;
                                            }
                                            std::uint64_t pChunkMask = UINT64_C(0);
                                            for (std::size_t i = cStart; i < cEnd; ++i)
                                            {
                                                pChunkMask |= (UINT64_C(1) << wordEntries[i].first);
                                            }
                                            helperOut << sIndent << "  if ((m_" << ow << " & UINT64_C(" << pChunkMask
                                                      << ")) != UINT64_C(0)) {\n";
                                            for (std::size_t i = cStart; i < cEnd; ++i)
                                            {
                                                const auto &[bitIdx, itemListPtr] = wordEntries[i];
                                                const std::uint64_t oBit = UINT64_C(1) << bitIdx;
                                                const std::string srcExpr = "pub." + itemListPtr->front()->srcFieldName;
                                                helperOut << sIndent << "    if ((m_" << ow << " & UINT64_C(" << oBit
                                                          << ")) != UINT64_C(0)) {\n";
                                                emitPortAssignments(*itemListPtr, srcExpr, sIndent + "      ");
                                                helperOut << sIndent << "    }\n";
                                            }
                                            helperOut << sIndent << "  }\n";
                                        }
                                    }
                                    helperOut << sIndent << "  dirty = true;\n"
                                              << sIndent << "}\n";
                                }
                            };

                            for (std::size_t sw = 0; sw < pubSenderMaskWords; ++sw)
                            {
                                const auto &bucket = senderBuckets[sw];
                                if (bucket.senderMask == UINT64_C(0)) continue;
                                if (bucket.senders.size() == 1u)
                                {
                                    helperOut << "  if ((active_pull_sender_mask_[" << sw
                                              << "u] & UINT64_C(" << bucket.senderMask << ")) != UINT64_C(0)) {\n";
                                    emitOneSenderPull(*bucket.senders.front().second, "    ");
                                    helperOut << "  }\n";
                                    continue;
                                }
                                helperOut << "  if (const std::uint64_t sMask = active_pull_sender_mask_[" << sw
                                          << "u] & UINT64_C(" << bucket.senderMask << "); sMask != UINT64_C(0)) {\n";
                                if (bucket.senders.size() < 6u)
                                {
                                    for (const auto &[sBit, grpPtr] : bucket.senders)
                                    {
                                        const std::uint64_t sBitMask = UINT64_C(1) << sBit;
                                        helperOut << "    if ((sMask & UINT64_C(" << sBitMask << ")) != UINT64_C(0)) {\n";
                                        emitOneSenderPull(*grpPtr, "      ");
                                        helperOut << "    }\n";
                                    }
                                }
                                else
                                {
                                    constexpr std::size_t kSenderChunkSize = 4u;
                                    for (std::size_t cStart = 0; cStart < bucket.senders.size(); cStart += kSenderChunkSize)
                                    {
                                        const std::size_t cEnd = std::min(bucket.senders.size(), cStart + kSenderChunkSize);
                                        if (cEnd - cStart == 1u)
                                        {
                                            const auto &[sBit, grpPtr] = bucket.senders[cStart];
                                            const std::uint64_t sBitMask = UINT64_C(1) << sBit;
                                            helperOut << "    if ((sMask & UINT64_C(" << sBitMask << ")) != UINT64_C(0)) {\n";
                                            emitOneSenderPull(*grpPtr, "      ");
                                            helperOut << "    }\n";
                                            continue;
                                        }
                                        std::uint64_t sChunkMask = UINT64_C(0);
                                        for (std::size_t i = cStart; i < cEnd; ++i)
                                        {
                                            sChunkMask |= (UINT64_C(1) << bucket.senders[i].first);
                                        }
                                        helperOut << "    if ((sMask & UINT64_C(" << sChunkMask << ")) != UINT64_C(0)) {\n";
                                        for (std::size_t i = cStart; i < cEnd; ++i)
                                        {
                                            const auto &[sBit, grpPtr] = bucket.senders[i];
                                            const std::uint64_t sBitMask = UINT64_C(1) << sBit;
                                            helperOut << "      if ((sMask & UINT64_C(" << sBitMask << ")) != UINT64_C(0)) {\n";
                                            emitOneSenderPull(*grpPtr, "        ");
                                            helperOut << "      }\n";
                                        }
                                        helperOut << "    }\n";
                                    }
                                }
                                helperOut << "  }\n";
                            }
                            helperOut << "  if (dirty) {\n"
                                      << "    " << unitInfo.memberName << "->input_change_words_ = in_chg;\n"
                                      << "    return true;\n"
                                      << "  }\n"
                                      << "  return false;\n";
                        }
                        else
                        {
                            helperOut << "  bool dirty = false;\n";
                            for (const auto &grp : unitPullDesc->senderGroups)
                            {
                                const auto &srcPub = publisherUnits[publisherIndexByInstance.at(grp.srcInstance)];
                                helperOut << "  if (" << srcPub.bankMemberName << "[pullBank].any_changed) {\n";
                                helperOut << "    const auto& pub = " << srcPub.bankMemberName << "[pullBank];\n";
                                for (const auto &item : grp.items)
                                {
                                    const std::string dstExpr = unitInfo.memberName + "->" + item.dstCppMember;
                                    const std::string srcExpr = "pub." + item.srcFieldName;
                                    const std::size_t slotIdx = item.dstInIdx * inputChangeStride;
                                    helperOut << "    if (pub.output_changes[" << item.srcOutIdx << "u]) {\n"
                                              << "      if (pub.output_changes[" << item.srcOutIdx << "u] != 2 || "
                                              << dstExpr << " != " << srcExpr << ") {\n"
                                              << "        " << unitInfo.memberName << "->input_changes_["
                                              << slotIdx << "u] = 1;\n"
                                              << "        dirty = true;\n"
                                              << "      }\n"
                                              << "      " << dstExpr << " = " << srcExpr << ";\n"
                                              << "    }\n";
                                }
                                helperOut << "  }\n";
                            }
                            helperOut << "  return dirty;\n";
                        }
                        helperOut << "}\n\n";
                    }
                    if (unitPublisherDesc != nullptr)
                    {
                        const std::size_t pubIdx = pubIdxIt->second;
                        helperOut << "void " + simClass + "::" << unitPublisherDesc->publishMethodName
                                  << "(std::size_t writeBank, std::size_t workerIndex) noexcept {\n";
                        helperOut << "  auto& pub = " << unitPublisherDesc->bankMemberName << "[writeBank];\n";
                        helperOut << "  if (!" << unitInfo.memberName << "->any_output_changed()) {\n"
                                  << "    if (pub.any_changed) pub.any_changed = false;\n"
                                  << "    return;\n"
                                  << "  }\n";
                        helperOut << "  pub.any_changed = true;\n";
                        if (bitmaskBoundaryActive)
                        {
                            helperOut << "  pub.is_first_eval = " << unitInfo.memberName << "->output_changes_first_eval_;\n";
                            helperOut << "  pub.output_change_words = " << unitInfo.memberName << "->output_change_words_;\n";
                            std::map<std::size_t, std::vector<const PublishedPortDesc *>> portsByWord;
                            for (const auto &p : unitPublisherDesc->ports)
                            {
                                portsByWord[p.outIdx / 64u].push_back(&p);
                            }
                            for (const auto &[ow, pList] : portsByWord)
                            {
                                if (pList.size() == 1u)
                                {
                                    const auto *p = pList.front();
                                    const std::uint64_t oBit = UINT64_C(1) << (p->outIdx % 64u);
                                    helperOut << "  if ((pub.output_change_words[" << ow << "u] & UINT64_C("
                                              << oBit << ")) != UINT64_C(0)) {\n"
                                              << "    pub." << p->fieldName << " = "
                                              << unitInfo.memberName << "->" << p->fieldName << ";\n"
                                              << "  }\n";
                                    continue;
                                }
                                std::uint64_t pubWordMask = UINT64_C(0);
                                for (const auto *p : pList)
                                {
                                    pubWordMask |= (UINT64_C(1) << (p->outIdx % 64u));
                                }
                                helperOut << "  if (const std::uint64_t m = pub.output_change_words[" << ow << "u]";
                                if (pubWordMask != UINT64_MAX)
                                {
                                    helperOut << " & UINT64_C(" << pubWordMask << ")";
                                }
                                helperOut << "; m != UINT64_C(0)) {\n";
                                if (pList.size() < 6u)
                                {
                                    for (const auto *p : pList)
                                    {
                                        const std::uint64_t oBit = UINT64_C(1) << (p->outIdx % 64u);
                                        helperOut << "    if ((m & UINT64_C(" << oBit << ")) != UINT64_C(0)) {\n"
                                                  << "      pub." << p->fieldName << " = "
                                                  << unitInfo.memberName << "->" << p->fieldName << ";\n"
                                                  << "    }\n";
                                    }
                                }
                                else
                                {
                                    constexpr std::size_t kPubChunkSize = 4u;
                                    for (std::size_t cStart = 0; cStart < pList.size(); cStart += kPubChunkSize)
                                    {
                                        const std::size_t cEnd = std::min(pList.size(), cStart + kPubChunkSize);
                                        if (cEnd - cStart == 1u)
                                        {
                                            const auto *p = pList[cStart];
                                            const std::uint64_t oBit = UINT64_C(1) << (p->outIdx % 64u);
                                            helperOut << "    if ((m & UINT64_C(" << oBit << ")) != UINT64_C(0)) {\n"
                                                      << "      pub." << p->fieldName << " = "
                                                      << unitInfo.memberName << "->" << p->fieldName << ";\n"
                                                      << "    }\n";
                                            continue;
                                        }
                                        std::uint64_t chunkMask = UINT64_C(0);
                                        for (std::size_t i = cStart; i < cEnd; ++i)
                                        {
                                            chunkMask |= (UINT64_C(1) << (pList[i]->outIdx % 64u));
                                        }
                                        helperOut << "    if ((m & UINT64_C(" << chunkMask << ")) != UINT64_C(0)) {\n";
                                        for (std::size_t i = cStart; i < cEnd; ++i)
                                        {
                                            const auto *p = pList[i];
                                            const std::uint64_t oBit = UINT64_C(1) << (p->outIdx % 64u);
                                            helperOut << "      if ((m & UINT64_C(" << oBit << ")) != UINT64_C(0)) {\n"
                                                      << "        pub." << p->fieldName << " = "
                                                      << unitInfo.memberName << "->" << p->fieldName << ";\n"
                                                      << "      }\n";
                                        }
                                        helperOut << "    }\n";
                                    }
                                }
                                helperOut << "  }\n";
                            }
                            const std::size_t pubWord = pubIdx / 64u;
                            const std::uint64_t pubBit = UINT64_C(1) << (pubIdx % 64u);
                            helperOut << "  if (phase_parallel_) {\n"
                                      << "    auto& worker = phase_workers_[workerIndex];\n"
                                      << "    worker.hasPendingUpdate = true;\n"
                                      << "    worker.publishedSenderMask[" << pubWord << "u] |= UINT64_C(" << pubBit << ");\n"
                                      << "    if (pub.is_first_eval) [[unlikely]] worker.publishedFirstEval = true;\n"
                                      << "  } else {\n"
                                      << "    host_pending_update_ = true;\n"
                                      << "    host_published_sender_mask_[" << pubWord << "u] |= UINT64_C(" << pubBit << ");\n"
                                      << "    if (pub.is_first_eval) [[unlikely]] host_published_first_eval_ = true;\n"
                                      << "  }\n";
                        }
                        else
                        {
                            helperOut << "  pub.output_changes = " << unitInfo.memberName << "->output_changes_;\n";
                            for (const auto &p : unitPublisherDesc->ports)
                            {
                                helperOut << "  if (pub.output_changes[" << p.outIdx << "u]) {\n"
                                          << "    pub." << p.fieldName << " = "
                                          << unitInfo.memberName << "->" << p.fieldName << ";\n"
                                          << "  }\n";
                            }
                            helperOut << "  if (phase_parallel_) {\n"
                                      << "    phase_workers_[workerIndex].hasPendingUpdate = true;\n"
                                      << "  } else {\n"
                                      << "    host_pending_update_ = true;\n"
                                      << "  }\n";
                        }
                        helperOut << "}\n\n";
                    }
                    unitPullPublishHelperDefs = helperOut.str();
                }

                {
                    const std::string methodName =
                        makeUniqueIdentifier("run_eval_" + instanceName, usedMethodIdentifiers) + "_";
                    std::ostringstream method;
                    if (receiverPullActive && !deferNegedgeCandidate)
                    {
                        method << unitPullPublishHelperDefs;
                    }
                    method << "void " + simClass + "::" << methodName << "(std::size_t workerIndex) {\n";
                    if (!receiverPullActive && !(repcutSkipEmptyUpdate && unitPhase == ManifestUnit::Phase::Normal && unitHasFinalUpdateMethod))
                    {
                        method << "  (void)workerIndex;\n";
                    }
                    method << "  PartTimingStats* partTimingStats = &part_timing_stats_["
                           << timingIndexIt->second << "];\n";
                    method << "  if (phase_parallel_) {\n";
                    method << "    assert(workerIndex < part_timing_worker_stats_.size());\n";
                    method << "    partTimingStats = &part_timing_worker_stats_[workerIndex]["
                           << timingIndexIt->second << "];\n";
                    method << "  }\n";
                    if (receiverPullActive)
                    {
                        if (unitPublisherDesc == nullptr)
                        {
                            method << "  (void)workerIndex;\n";
                        }
                        method << "  const auto pullBegin = " << clockNowExpr() << ";\n";
                        if (unitPullDesc != nullptr)
                        {
                            method << "  bool pulledInputsDirty = false;\n"
                                   << "  if (active_pull_bank_ >= 0) {\n"
                                   << "    pulledInputsDirty = " << unitPullDesc->pullMethodName
                                   << "(static_cast<std::size_t>(active_pull_bank_));\n"
                                   << "  }\n";
                        }
                        method << "  const auto evalBegin = " << clockNowExpr() << ";\n";
                        emitTopInputLoadsForUnit(method, instanceName, 1);
                        method << "  // eval " << instanceName << "\n";
                        method << "  " << unitInfo.memberName << "->"
                               << (!unitInfo.inputIndexByName.empty()
                                       ? (unitPullDesc != nullptr
                                              ? std::string("eval_tracked_repcut(pulledInputsDirty)")
                                              : std::string("eval_tracked_repcut(false)"))
                                       : std::string("eval()"))
                               << ";\n";
                        const bool hasPub = (unitPublisherDesc != nullptr);
                        if (hasPub)
                        {
                            method << "  const auto evalEnd = " << clockNowExpr() << ";\n";
                            method << "  " << unitPublisherDesc->publishMethodName
                                   << "(active_write_bank_, workerIndex);\n";
                            method << "  const auto publishEnd = " << clockNowExpr() << ";\n";
                            method << "  partTimingStats->input_apply_ns += "
                                   << clockElapsedExpr("pullBegin", "evalBegin") << ";\n";
                            method << "  partTimingStats->eval_ns += "
                                   << clockElapsedExpr("evalBegin", "evalEnd") << ";\n";
                            method << "  partTimingStats->update_push_ns += "
                                   << clockElapsedExpr("evalEnd", "publishEnd") << ";\n";
                            method << "  partTimingStats->total_ns += "
                                   << clockElapsedExpr("pullBegin", "publishEnd") << ";\n";
                        }
                        else
                        {
                            method << "  const auto evalEnd = " << clockNowExpr() << ";\n";
                            method << "  partTimingStats->input_apply_ns += "
                                   << clockElapsedExpr("pullBegin", "evalBegin") << ";\n";
                            method << "  partTimingStats->eval_ns += "
                                   << clockElapsedExpr("evalBegin", "evalEnd") << ";\n";
                            method << "  partTimingStats->total_ns += "
                                   << clockElapsedExpr("pullBegin", "evalEnd") << ";\n";
                        }
                    }
                    else
                    {
                        method << "  const auto evalBegin = " << clockNowExpr() << ";\n";
                        if (repcutFuseLoadEpoch)
                        {
                            emitTopInputLoadsForUnit(method, instanceName, 1);
                        }
                        method << "  // eval " << instanceName << "\n";
                        const std::string dirtyFlagExpr =
                            unitPhase == ManifestUnit::Phase::Early ? "early_inputs_dirty_" : "normal_inputs_dirty_";
                        method << "  " << unitInfo.memberName << "->"
                               << (!unitInfo.inputIndexByName.empty()
                                       ? (repcutInputSummary
                                              ? ("eval_tracked_repcut(" + dirtyFlagExpr + ")")
                                              : std::string("eval_tracked()"))
                                       : std::string("eval()"))
                               << ";\n";
                        if (repcutSkipEmptyUpdate && unitPhase == ManifestUnit::Phase::Normal && unitHasFinalUpdateMethod)
                        {
                            method << "  if (" << unitInfo.memberName << "->any_output_changed()) {\n"
                                   << "    if (phase_parallel_) {\n"
                                   << "      phase_workers_[workerIndex].hasPendingUpdate = true;\n"
                                   << "    } else {\n"
                                   << "      host_pending_update_ = true;\n"
                                   << "    }\n"
                                   << "  }\n";
                        }
                        method << "  const auto evalEnd = " << clockNowExpr() << ";\n";
                        method << "  partTimingStats->eval_ns += " << clockElapsedExpr("evalBegin", "evalEnd") << ";\n";
                        method << "  partTimingStats->total_ns += " << clockElapsedExpr("evalBegin", "evalEnd") << ";\n";
                    }
                    method << "}\n";
                    evalMethods.push_back(PhaseMethodDef{
                        instanceName,
                        methodName,
                        {unitInfo.modelType},
                        method.str(),
                        unitPhase,
                    });
                }

                if (deferNegedgeCandidate && unitPhase == ManifestUnit::Phase::Normal)
                {
                    const std::string fusedMethodName =
                        makeUniqueIdentifier("run_fused_eval_" + instanceName, usedMethodIdentifiers) + "_";
                    std::ostringstream method;
                    if (receiverPullActive)
                    {
                        method << unitPullPublishHelperDefs;
                    }
                    method << "void " + simClass + "::" << fusedMethodName << "(std::size_t workerIndex) {\n";
                    method << "  PartTimingStats* partTimingStats = &part_timing_stats_["
                           << timingIndexIt->second << "];\n";
                    method << "  if (phase_parallel_) {\n";
                    method << "    assert(workerIndex < part_timing_worker_stats_.size());\n";
                    method << "    partTimingStats = &part_timing_worker_stats_[workerIndex]["
                           << timingIndexIt->second << "];\n";
                    method << "  }\n";
                    const bool unitSingleEvalFused =
                        deferNegedgePlan.singleEvalFusedClockShimPortByInstance.contains(instanceName) &&
                        !outgoingNegEdgesByInstance.contains(instanceName) &&
                        !incomingNegEdgesByInstance.contains(instanceName) &&
                        !unitInfo.inputIndexByName.empty();
                    if (unitSingleEvalFused)
                    {
                        if (receiverPullActive)
                        {
                            if (unitPublisherDesc == nullptr)
                            {
                                method << "  (void)workerIndex;\n";
                            }
                            method << "  const auto pullBegin = " << clockNowExpr() << ";\n";
                            if (unitPullDesc != nullptr)
                            {
                                method << "  bool negInputsDirty = false;\n"
                                       << "  if (active_pull_bank_ >= 0) {\n"
                                       << "    negInputsDirty = " << unitPullDesc->pullMethodName
                                       << "(static_cast<std::size_t>(active_pull_bank_));\n"
                                       << "  }\n";
                            }
                            method << "  const auto evalBegin = " << clockNowExpr() << ";\n";
                            emitTopInputLoadsForUnit(method, instanceName, 1);
                            method << "  // single-eval fused negedge+posedge " << instanceName << "\n";
                            method << "  " << unitInfo.memberName << "->"
                                   << (unitPullDesc != nullptr
                                           ? std::string("eval_fused_posedge_repcut(negInputsDirty)")
                                           : std::string("eval_fused_posedge_repcut(false)"))
                                   << ";\n";
                        }
                        else
                        {
                            method << "  const auto evalBegin = " << clockNowExpr() << ";\n";
                            emitTopInputLoadsForUnit(method, instanceName, 1);
                            method << "  // single-eval fused negedge+posedge " << instanceName << "\n";
                            method << "  " << unitInfo.memberName
                                   << "->eval_fused_posedge_repcut(deferred_normal_inputs_dirty_);\n";
                        }
                    }
                    else
                    {
                    if (receiverPullActive)
                    {
                        if (unitPublisherDesc == nullptr)
                        {
                            method << "  (void)workerIndex;\n";
                        }
                        method << "  const auto pullBegin = " << clockNowExpr() << ";\n";
                        if (unitPullDesc != nullptr)
                        {
                            method << "  bool negInputsDirty = false;\n"
                                   << "  if (active_pull_bank_ >= 0) {\n"
                                   << "    negInputsDirty = " << unitPullDesc->pullMethodName
                                   << "(static_cast<std::size_t>(active_pull_bank_));\n"
                                   << "  }\n";
                        }
                        method << "  const auto evalBegin = " << clockNowExpr() << ";\n";
                        emitTopInputLoadsForUnitWithPrefix(method, instanceName, 1, "deferred_");
                        method << "  // fused negedge eval " << instanceName << "\n";
                        method << "  " << unitInfo.memberName << "->"
                               << (!unitInfo.inputIndexByName.empty()
                                       ? (unitPullDesc != nullptr
                                              ? std::string("eval_tracked_repcut(negInputsDirty)")
                                              : std::string("eval_tracked_repcut(false)"))
                                       : std::string("eval()"))
                               << ";\n";
                    }
                    else
                    {
                        method << "  const auto evalBegin = " << clockNowExpr() << ";\n";
                        emitTopInputLoadsForUnitWithPrefix(method, instanceName, 1, "deferred_");
                        method << "  // fused negedge eval " << instanceName << "\n";
                        method << "  " << unitInfo.memberName << "->"
                               << (!unitInfo.inputIndexByName.empty()
                                       ? std::string("eval_tracked_repcut(deferred_normal_inputs_dirty_)")
                                       : std::string("eval()"))
                               << ";\n";
                    }
                    if (const auto outIt = outgoingNegEdgesByInstance.find(instanceName);
                        outIt != outgoingNegEdgesByInstance.end() && !outIt->second.empty())
                    {
                        method << "  if (" << unitInfo.memberName << "->any_output_changed()) {\n";
                        for (const std::size_t ord : outIt->second)
                        {
                            const auto &desc = negEdgeDescs[ord];
                            const std::string outExpr =
                                unitInfo.memberName + "->" + unitInfo.portCppMemberByName.at(desc.senderPort);
                            if (bitmaskBoundaryActive)
                            {
                                const std::size_t outW = desc.senderTrackedOutIdx / 64u;
                                const std::uint64_t outBit = UINT64_C(1) << (desc.senderTrackedOutIdx % 64u);
                                method << "    if ((" << unitInfo.memberName << "->output_change_words_["
                                       << outW << "u] & UINT64_C(" << outBit << ")) != UINT64_C(0)) {\n";
                            }
                            else
                            {
                                method << "    if (" << unitInfo.memberName << "->output_changes_["
                                       << desc.senderTrackedOutIdx << "u] != 0) {\n";
                            }
                            method << "      " << desc.stagingMemberName << " = " << outExpr << ";\n"
                                   << "      neg_edge_changed_epoch_[" << ord << "u] = fused_sync_epoch_;\n"
                                   << "    }\n";
                        }
                        method << "  }\n";
                        const std::size_t senderEvalIdx = evalOrderIndexByInstance.at(instanceName);
                        method << "  neg_unit_done_epoch_[" << senderEvalIdx
                               << "u].epoch.store(fused_sync_epoch_, std::memory_order_release);\n";
                    }
                    bool hasIncomingNeg = false;
                    if (const auto inIt = incomingNegEdgesByInstance.find(instanceName);
                        inIt != incomingNegEdgesByInstance.end() && !inIt->second.empty())
                    {
                        hasIncomingNeg = true;
                        method << "  bool posInputsDirty = false;\n";
                        const std::size_t selfEvalIdx = evalOrderIndexByInstance.at(instanceName);
                        std::set<std::size_t> waitedSenders;
                        for (const auto &[ord, sinkPort] : inIt->second)
                        {
                            (void)sinkPort;
                            if (negEdgeDescs[ord].senderEvalIndex != selfEvalIdx)
                            {
                                waitedSenders.insert(negEdgeDescs[ord].senderEvalIndex);
                            }
                        }
                        for (const std::size_t senderEvalIdx : waitedSenders)
                        {
                            method << "  while (neg_unit_done_epoch_[" << senderEvalIdx
                                   << "u].epoch.load(std::memory_order_acquire) != fused_sync_epoch_) {\n"
                                   << "    spin_pause_();\n"
                                   << "  }\n";
                        }
                        for (const auto &[ord, sinkPort] : inIt->second)
                        {
                            const auto &desc = negEdgeDescs[ord];
                            const std::string dstExpr =
                                unitInfo.memberName + "->" + unitInfo.portCppMemberByName.at(sinkPort);
                            const auto &dstDesc = unitInfo.portDescByName.at(sinkPort);
                            const auto inputIndexIt = unitInfo.inputIndexByName.find(sinkPort);
                            method << "  if (neg_edge_changed_epoch_[" << ord << "u] == fused_sync_epoch_) {\n";
                            if (inputIndexIt != unitInfo.inputIndexByName.end())
                            {
                                const std::string markDirty = bitmaskBoundaryActive
                                    ? ("(" + unitInfo.memberName + "->input_change_words_[" +
                                       std::to_string(inputIndexIt->second / 64u) + "u] |= UINT64_C(" +
                                       std::to_string(UINT64_C(1) << (inputIndexIt->second % 64u)) +
                                       "), posInputsDirty = true)")
                                    : ("(" + unitInfo.memberName + "->input_changes_[" +
                                       std::to_string(inputIndexIt->second * inputChangeStride) +
                                       "u] = 1, posInputsDirty = true)");
                                emitAssign(method,
                                           dstExpr,
                                           dstDesc.isWide,
                                           dstDesc.wordCount,
                                           desc.stagingMemberName,
                                           desc.stagingDesc.isWide,
                                           desc.stagingDesc.wordCount,
                                           2,
                                           true,
                                           markDirty);
                            }
                            else
                            {
                                emitAssign(method,
                                           dstExpr,
                                           dstDesc.isWide,
                                           dstDesc.wordCount,
                                           desc.stagingMemberName,
                                           desc.stagingDesc.isWide,
                                           desc.stagingDesc.wordCount,
                                           2,
                                           true);
                            }
                            method << "  }\n";
                        }
                    }
                    emitTopInputLoadsForUnit(method, instanceName, 1);
                    method << "  // fused posedge eval " << instanceName << "\n";
                    method << "  " << unitInfo.memberName << "->"
                           << (!unitInfo.inputIndexByName.empty()
                                   ? (hasIncomingNeg
                                          ? std::string("eval_tracked_repcut(posInputsDirty)")
                                          : std::string("eval_tracked_repcut(false)"))
                                   : std::string("eval()"))
                           << ";\n";
                    }
                    if (receiverPullActive)
                    {
                        if (unitPublisherDesc != nullptr)
                        {
                            method << "  const auto evalEnd = " << clockNowExpr() << ";\n";
                            method << "  " << unitPublisherDesc->publishMethodName
                                   << "(active_write_bank_, workerIndex);\n";
                            method << "  const auto publishEnd = " << clockNowExpr() << ";\n";
                            method << "  partTimingStats->input_apply_ns += "
                                   << clockElapsedExpr("pullBegin", "evalBegin") << ";\n";
                            method << "  partTimingStats->eval_ns += "
                                   << clockElapsedExpr("evalBegin", "evalEnd") << ";\n";
                            method << "  partTimingStats->update_push_ns += "
                                   << clockElapsedExpr("evalEnd", "publishEnd") << ";\n";
                            method << "  partTimingStats->total_ns += "
                                   << clockElapsedExpr("pullBegin", "publishEnd") << ";\n";
                        }
                        else
                        {
                            method << "  const auto evalEnd = " << clockNowExpr() << ";\n";
                            method << "  partTimingStats->input_apply_ns += "
                                   << clockElapsedExpr("pullBegin", "evalBegin") << ";\n";
                            method << "  partTimingStats->eval_ns += "
                                   << clockElapsedExpr("evalBegin", "evalEnd") << ";\n";
                            method << "  partTimingStats->total_ns += "
                                   << clockElapsedExpr("pullBegin", "evalEnd") << ";\n";
                        }
                    }
                    else
                    {
                        if (unitHasFinalUpdateMethod)
                        {
                            method << "  if (" << unitInfo.memberName << "->any_output_changed()) {\n"
                                   << "    if (phase_parallel_) {\n"
                                   << "      phase_workers_[workerIndex].hasPendingUpdate = true;\n"
                                   << "    } else {\n"
                                   << "      host_pending_update_ = true;\n"
                                   << "    }\n"
                                   << "  }\n";
                        }
                        method << "  const auto evalEnd = " << clockNowExpr() << ";\n";
                        method << "  const auto evalElapsed = " << clockElapsedExpr("evalBegin", "evalEnd") << ";\n";
                        method << "  partTimingStats->eval_ns += evalElapsed;\n";
                        method << "  partTimingStats->total_ns += evalElapsed;\n";
                    }
                    method << "}\n";
                    fusedEvalMethods.push_back(PhaseMethodDef{
                        instanceName,
                        fusedMethodName,
                        {unitInfo.modelType},
                        method.str(),
                        unitPhase,
                    });
                }

                auto appendUpdateMethod = [&](ManifestEdge::PublishPhase publishPhase,
                                              ManifestUnit::Phase schedulePhase,
                                              std::string_view methodTag)
                {
                    if (receiverPullActive && publishPhase == ManifestEdge::PublishPhase::Final)
                    {
                        return;
                    }
                    std::ostringstream body;
                    bool methodHasUntrackedUnitUpdates = false;
                    const bool wroteBody =
                        (repcutSkipEmptyUpdate && publishPhase == ManifestEdge::PublishPhase::Final)
                            ? (unitHasFinalUpdateMethod ? (body << unitFinalUpdateBody.str(),
                                                           methodHasUntrackedUnitUpdates = unitHasUntrackedFinal,
                                                           true)
                                                        : false)
                            : emitUnitUpdatesForUnit(body,
                                                     instanceName,
                                                     publishPhase,
                                                     1,
                                                     true,
                                                     !repcutSkipEmptyUpdate,
                                                     &methodHasUntrackedUnitUpdates);
                    if (wroteBody)
                    {
                        std::unordered_set<std::string> seenMethodModels;
                        std::vector<std::string> methodModels;
                        seenMethodModels.insert(unitInfo.modelType);
                        methodModels.push_back(unitInfo.modelType);
                        for (const auto &edge : manifest.connections)
                        {
                            if (edge.driver.kind != DriverDesc::Kind::Unit || edge.driver.instanceName != instanceName)
                            {
                                continue;
                            }
                            if (edge.publishPhase != publishPhase)
                            {
                                continue;
                            }
                            for (const auto &sink : edge.sinks)
                            {
                                if (sink.kind != SinkDesc::Kind::Unit)
                                {
                                    continue;
                                }
                                const auto sinkUnitIt = unitInfoByInstance.find(sink.instanceName);
                                if (sinkUnitIt == unitInfoByInstance.end())
                                {
                                    continue;
                                }
                                const auto &sinkModelType = sinkUnitIt->second.modelType;
                                if (seenMethodModels.insert(sinkModelType).second)
                                {
                                    methodModels.push_back(sinkModelType);
                                }
                            }
                        }

                        const std::string methodName =
                            makeUniqueIdentifier("run_update_" + std::string(methodTag) + "_" + instanceName,
                                                 usedMethodIdentifiers) +
                            "_";
                        std::ostringstream method;
                        method << "void " + simClass + "::" << methodName << "(std::size_t workerIndex) {\n";
                        if (repcutSkipEmptyUpdate && !methodHasUntrackedUnitUpdates)
                        {
                            method << "  if (!" << unitInfo.memberName << "->any_output_changed()) {\n"
                                   << "    return;\n"
                                   << "  }\n";
                        }
                        method << "  PartTimingStats* partTimingStats = &part_timing_stats_["
                               << timingIndexIt->second << "];\n";
                        method << "  if (phase_parallel_) {\n";
                        method << "    assert(workerIndex < part_timing_worker_stats_.size());\n";
                        method << "    partTimingStats = &part_timing_worker_stats_[workerIndex]["
                               << timingIndexIt->second << "];\n";
                        method << "  }\n";
                        method << "  const auto updatePushBegin = " << clockNowExpr() << ";\n";
                        method << body.str();
                        method << "  const auto updatePushEnd = " << clockNowExpr() << ";\n";
                        method << "  partTimingStats->update_push_ns += "
                               << clockElapsedExpr("updatePushBegin", "updatePushEnd") << ";\n";
                        method << "  partTimingStats->total_ns += "
                               << clockElapsedExpr("updatePushBegin", "updatePushEnd") << ";\n";
                        method << "}\n";
                        updateMethods.push_back(PhaseMethodDef{
                            instanceName,
                            methodName,
                            std::move(methodModels),
                            method.str(),
                            schedulePhase,
                        });
                    }
                };
                if (unitPhase == ManifestUnit::Phase::Early)
                {
                    appendUpdateMethod(ManifestEdge::PublishPhase::EarlyEffect,
                                       ManifestUnit::Phase::Early,
                                       "early");
                }
                appendUpdateMethod(ManifestEdge::PublishPhase::Final,
                                   ManifestUnit::Phase::Normal,
                                   "final");
            }

            const bool deferNegedgeActive =
                deferNegedgeCandidate && !hasAnyUntrackedFinalUpdates &&
                fusedEvalMethods.size() == evalMethods.size();

            auto loadChunks = chunkEntriesByEstimatedSize(
                loadMethods, [](const PhaseMethodDef &method) { return method.definition.size(); }, kLoadChunkTargetBytes);
            auto evalChunks = chunkEntriesByEstimatedSize(
                evalMethods, [](const PhaseMethodDef &method) { return method.definition.size(); }, kEvalChunkTargetBytes);
            auto fusedEvalChunks = deferNegedgeActive
                ? chunkEntriesByEstimatedSize(
                      fusedEvalMethods,
                      [](const PhaseMethodDef &method) { return method.definition.size(); },
                      kEvalChunkTargetBytes)
                : std::vector<std::vector<std::size_t>>{};
            auto updateChunks = chunkEntriesByEstimatedSize(
                updateMethods, [](const PhaseMethodDef &method) { return method.definition.size(); }, kUpdateChunkTargetBytes);

            auto emitSourcePreamble = [&](std::ostream &out, const std::vector<std::string> &modelTypes)
            {
                out << "#include \"" + simStem + ".h\"\n\n";
                for (const auto &modelType : modelTypes)
                {
                    out << "#include \"" << modelType << ".h\"\n";
                }
                if (!modelTypes.empty())
                {
                    out << "\n";
                }
            };

            std::ostringstream header;
            header << "#ifndef " + simGuard + "\n";
            header << "#define " + simGuard + "\n\n";
            header << "#include <array>\n";
            header << "#include <atomic>\n";
            if (bitmaskBoundaryActive) header << "#include <bit>\n";
            if (grhSim) header << "#include <cassert>\n";
            header << "#include <chrono>\n";
            header << "#include <condition_variable>\n";
            header << "#include <cstddef>\n";
            header << "#include <cstdint>\n";
            if (grhSim) header << "#include <cstring>\n";
            header << "#include <exception>\n";
            header << "#include <memory>\n";
            header << "#include <mutex>\n";
            header << "#include <stdexcept>\n";
            header << "#include <string>\n";
            header << "#include <thread>\n";
            header << "#include <vector>\n";
            if (!grhSim) header << "#include <verilated.h>\n\n";
            else header << "\n";
            for (const auto &modelType : modelTypesInOrder)
            {
                header << "class " << modelType << ";\n";
            }
            if (!modelTypesInOrder.empty())
            {
                header << "\n";
            }
            header << "class " + simClass + " {\n";
            header << "public:\n";
            header << "  " + simClass + "();\n";
            header << "  ~" + simClass + "();\n";
            if (grhSim)
            {
                header << "  void init();\n";
                header << "  void set_runtime_profile_enabled(bool enabled);\n";
                header << "  void dump_runtime_profile() const;\n";
            }
            header << "  void step();\n";
            header << "  void flush_deferred_step();\n";
            header << "  void at_clone();\n";
            if (!topInputs.empty())
            {
                header << "\n";
                for (const auto &signal : topInputs)
                {
                    header << "  void set_" << sanitizeIdentifier(signal.originalName) << "("
                           << signal.desc.typeName;
                    if (signal.desc.isWide)
                    {
                        header << " const& value) { " << signal.memberName << " = value; }\n";
                    }
                    else
                    {
                        header << " value) { " << signal.memberName << " = value; }\n";
                    }
                }
            }
            if (!topOutputs.empty())
            {
                header << "\n";
                for (const auto &signal : topOutputs)
                {
                    header << "  ";
                    if (signal.desc.isWide)
                    {
                        header << "const " << signal.desc.typeName << "& ";
                    }
                    else
                    {
                        header << signal.desc.typeName << " ";
                    }
                    header << "get_" << sanitizeIdentifier(signal.originalName) << "() const { return "
                           << signal.memberName << "; }\n";
                }
            }
            header << "\nprivate:\n";
            header << "  using StepFn = void (" + simClass + "::*)(std::size_t);\n";
            header << "  using WolviClock = std::chrono::steady_clock;\n\n";
            header << "  template <typename WideDst, typename WideSrc>\n";
            header << "  static void copy_wide_words_(WideDst& dst, const WideSrc& src, std::size_t words) {\n";
            header << "    for (std::size_t i = 0; i < words; ++i) {\n";
            header << "      dst[i] = src[i];\n";
            header << "    }\n";
            header << "  }\n\n";
            if (grhSim)
            {
                // Plain scalar/array port storage has no write side effects. Avoid
                // taking write ownership of unchanged inter-partition data;
                // comparing the current destination also handles init/reinit.
                header << "  template <typename T>\n";
                header << "  static void copy_changed_scalar_(T& dst, const T& src) {\n";
                header << "    const T value = src;\n";
                header << "    if (dst != value) dst = value;\n";
                header << "  }\n\n";
                for (unsigned variant = 0; variant < (inputDirtyTracking ? 2u : 1u); ++variant)
                {
                    const bool tracked = variant != 0;
                    header << "  template <std::size_t D, std::size_t S>\n";
                    header << "  static " << (tracked ? "bool copy_tracked" : "void copy_changed")
                           << "_wide_words_(std::array<std::uint64_t, D>& dst,\n";
                    header << "                                       const std::array<std::uint64_t, S>& src, std::size_t words) {\n";
                    header << "    assert(words <= D && words <= S);\n";
                    if (tracked)
                    {
                        header << "    bool changed = false;\n";
                    }
                    header << "    std::size_t offset = 0;\n";
                    header << "#ifdef __clang__\n";
                    header << "#pragma clang loop unroll(disable)\n";
                    header << "#endif\n";
                    header << "    for (; offset + 8 <= words; offset += 8) {\n";
                    // Keep this chunk's source values for both comparison and
                    // conditional stores, avoiding repeated loads/library calls.
                    header << "      const std::array<std::uint64_t, 8> values{\n";
                    header << "        src[offset], src[offset+1], src[offset+2], src[offset+3],\n";
                    header << "        src[offset+4], src[offset+5], src[offset+6], src[offset+7]};\n";
                    header << "      std::uint64_t difference = 0;\n";
                    header << "      for (std::size_t i = 0; i < 8; ++i)\n";
                    header << "        difference |= dst[offset+i] ^ values[i];\n";
                    header << "      if (difference != 0)" << (tracked ? " {\n" : "\n");
                    if (tracked)
                    {
                        header << "        changed = true;\n";
                    }
                    header << "        std::memcpy(dst.data() + offset, values.data(), 64);\n";
                    if (tracked) header << "      }\n";
                    header << "    }\n";
                    header << "    if (offset < words && std::memcmp(dst.data() + offset, src.data() + offset,\n";
                    header << "                                      (words - offset) * 8) != 0)"
                           << (tracked ? " {\n" : "\n");
                    if (tracked)
                    {
                        header << "      changed = true;\n";
                    }
                    header << "      std::memcpy(dst.data() + offset, src.data() + offset, (words - offset) * 8);\n";
                    if (tracked)
                    {
                        header << "    }\n";
                        header << "    return changed;\n";
                    }
                    header << "  }\n\n";
                }
            }
            header << "  template <typename WideDst, std::size_t N>\n";
            header << "  static void copy_to_verilated_(WideDst& dst, const std::array<" << (grhSim ? "std::uint64_t" : "WData") << ", N>& src) {\n";
            header << "    for (std::size_t i = 0; i < N; ++i) {\n";
            header << "      dst[i] = src[i];\n";
            header << "    }\n";
            header << "  }\n\n";
            header << "  template <std::size_t N, typename WideSrc>\n";
            header << "  static void copy_from_verilated_(std::array<" << (grhSim ? "std::uint64_t" : "WData") << ", N>& dst, const WideSrc& src) {\n";
            header << "    for (std::size_t i = 0; i < N; ++i) {\n";
            header << "      dst[i] = src[i];\n";
            header << "    }\n";
            header << "  }\n\n";
            header << "  static std::uint64_t elapsed_ns_(WolviClock::time_point begin, WolviClock::time_point end) {\n";
            header << "    return static_cast<std::uint64_t>(\n";
            header << "        std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin).count());\n";
            header << "  }\n\n";
            if (fastTscTiming)
            {
                header << "#if defined(__x86_64__)\n";
                header << "  static std::uint64_t read_fast_tick_() noexcept { return __builtin_ia32_rdtsc(); }\n";
                header << "  static std::uint64_t elapsed_ticks_(std::uint64_t begin, std::uint64_t end) noexcept {\n";
                header << "    return end >= begin ? (end - begin) : 0;\n";
                header << "  }\n";
                header << "#else\n";
                header << "  static WolviClock::time_point read_fast_tick_() noexcept { return WolviClock::now(); }\n";
                header << "  static std::uint64_t elapsed_ticks_(WolviClock::time_point begin, WolviClock::time_point end) noexcept {\n";
                header << "    return elapsed_ns_(begin, end);\n";
                header << "  }\n";
                header << "#endif\n";
                header << "  static std::uint64_t scale_ticks_to_ns_(std::uint64_t ticks, double scale) noexcept {\n";
                header << "    return static_cast<std::uint64_t>(static_cast<double>(ticks) * scale + 0.5);\n";
                header << "  }\n";
                header << "  double get_tsc_to_ns_scale_() const noexcept;\n\n";
            }
            if (deferNegedgeActive)
            {
                header << "  static void spin_pause_() noexcept {\n";
                header << "#if defined(__i386__) || defined(__x86_64__)\n";
                header << "    __builtin_ia32_pause();\n";
                header << "#elif defined(__aarch64__)\n";
                header << "    asm volatile(\"yield\");\n";
                header << "#else\n";
                header << "    std::this_thread::yield();\n";
                header << "#endif\n";
                header << "  }\n\n";
                if (!negEdgeDescs.empty())
                {
                    header << "  struct alignas(64) NegUnitSyncSlot {\n";
                    header << "    std::atomic<std::uint64_t> epoch{0};\n";
                    header << "  };\n\n";
                }
            }
            header << "  struct alignas(64) PhaseWorker {\n";
            header << "    std::thread thread;\n";
            header << "    std::mutex mutex;\n";
            header << "    std::condition_variable cv;\n";
            header << "    bool hasWork{false};\n";
            header << "    bool completed{false};\n";
            header << "    bool stop{false};\n";
            header << "    std::atomic<bool> workFast{false};\n";
            header << "    std::atomic<bool> completedFast{false};\n";
            header << "    std::atomic<bool> stopFast{false};\n";
            header << "    std::exception_ptr error;\n";
            if (repcutFuseLoadEpoch || repcutSkipEmptyUpdate)
            {
                header << "    alignas(64) std::atomic<std::uint64_t> completedEpoch{0};\n";
                header << "    std::atomic<bool> hasError{false};\n";
                header << "    bool hasPendingUpdate{false};\n";
                if (bitmaskBoundaryActive)
                {
                    header << "    std::array<std::uint64_t, " << pubSenderMaskWords
                           << "> publishedSenderMask{};\n"
                           << "    bool publishedFirstEval{false};\n";
                }
            }
            header << "  };\n\n";
            if (repcutFuseLoadEpoch)
            {
                header << "  struct alignas(64) BroadcastPhaseState {\n";
                header << "    std::atomic<std::uint64_t> epoch{0};\n";
                header << "    const std::vector<StepFn>* fns{nullptr};\n";
                header << "  };\n\n";
            }
            header << "  struct alignas(64) PartTimingStats {\n";
            header << "    std::uint64_t input_apply_ns{};\n";
            header << "    std::uint64_t eval_ns{};\n";
            header << "    std::uint64_t update_push_ns{};\n";
            header << "    std::uint64_t total_ns{};\n";
            header << "  };\n\n";
            header << "  struct StepTimingStats {\n";
            header << "    std::uint64_t steps{};\n";
            header << "    std::uint64_t barrier_dispatches{};\n";
            header << "    std::uint64_t fused_pairs{};\n";
            header << "    std::uint64_t input_load_ns{};\n";
            header << "    std::uint64_t part_eval_ns{};\n";
            header << "    std::uint64_t global_update_ns{};\n";
            header << "    std::uint64_t total_ns{};\n";
            header << "  };\n\n";
            header << "  void register_step_fns_();\n";
            header << "  void initialize_phase_workers_();\n";
            header << "  void shutdown_phase_workers_();\n";
            header << "  void phase_worker_loop_(std::size_t workerIndex);\n";
            header << "  void run_host_phase_(const std::vector<StepFn>& phaseFns);\n";
            header << "  " << (repcutSkipEmptyUpdate ? "bool" : "void")
                   << " run_phase_workers_(const std::vector<StepFn>& phaseFns);\n";
            header << "  void run_phase_batch_(const std::vector<StepFn>& phaseFns,\n";
            header << "                        std::size_t workerIndex,\n";
            header << "                        std::size_t workerCount);\n";
            if (repcutSkipEmptyUpdate)
            {
                if (hasEarlyTopOutputs)
                {
                    header << "  void refresh_early_top_outputs_();\n";
                }
                if (hasFinalTopOutputs)
                {
                    header << "  void refresh_final_top_outputs_();\n";
                }
            }
            header << "  PartTimingStats collect_part_timing_stats_(std::size_t partIndex) const;\n";
            header << "  void report_step_timing_() const;\n";
            header << "  void report_part_timing_() const;\n";
            header << "  void dump_timing_jsonl_() const;\n";
            if (deferNegedgeActive)
            {
                header << "  bool can_defer_negedge_step_() const noexcept;\n";
                header << "  bool can_fuse_deferred_with_current_() const noexcept;\n";
                header << "  void snapshot_pos_defer_baseline_() noexcept;\n";
                header << "  void run_single_step_();\n";
                header << "  void flush_deferred_negedge_();\n";
                header << "  void run_fused_negedge_posedge_step_();\n";
            }
            for (const auto &method : loadMethods)
            {
                header << "  void " << method.methodName << "(std::size_t workerIndex);\n";
            }
            for (const auto &method : evalMethods)
            {
                header << "  void " << method.methodName << "(std::size_t workerIndex);\n";
            }
            if (deferNegedgeActive)
            {
                for (const auto &method : fusedEvalMethods)
                {
                    header << "  void " << method.methodName << "(std::size_t workerIndex);\n";
                }
            }
            for (const auto &method : updateMethods)
            {
                header << "  void " << method.methodName << "(std::size_t workerIndex);\n";
            }
            if (receiverPullActive)
            {
                for (const auto &instanceName : evalOrder)
                {
                    if (const auto pullIt = receiverPullByInstance.find(instanceName);
                        pullIt != receiverPullByInstance.end())
                    {
                        if (bitmaskBoundaryActive)
                        {
                            header << "#if defined(__GNUC__) || defined(__clang__)\n"
                                   << "  __attribute__((noinline, cold))\n"
                                   << "#endif\n"
                                   << "  bool " << pullIt->second.pullFirstEvalMethodName
                                   << "(std::size_t pullBank) noexcept;\n";
                        }
                        header << "  bool " << pullIt->second.pullMethodName
                               << "(std::size_t pullBank) noexcept;\n";
                    }
                    if (const auto pubIt = publisherIndexByInstance.find(instanceName);
                        pubIt != publisherIndexByInstance.end())
                    {
                        header << "  void " << publisherUnits[pubIt->second].publishMethodName
                               << "(std::size_t writeBank, std::size_t workerIndex) noexcept;\n";
                    }
                }
            }
            header << "\n";
            for (const auto &signal : constSignals)
            {
                header << "  static const " << signal.desc.typeName << " " << signal.memberName << ";\n";
            }
            if (!constSignals.empty())
            {
                header << "\n";
            }
            for (const auto &unit : manifest.units)
            {
                const auto &unitInfo = unitInfoByInstance.at(unit.instanceName);
                header << "  std::unique_ptr<" << unitInfo.modelType << "> " << unitInfo.memberName << ";\n";
            }
            if (!manifest.units.empty())
            {
                header << "\n";
            }
            header << "  std::vector<StepFn> load_step_fns_;\n";
            header << "  std::vector<StepFn> early_eval_step_fns_;\n";
            header << "  std::vector<StepFn> early_update_step_fns_;\n";
            header << "  std::vector<StepFn> normal_eval_step_fns_;\n";
            if (deferNegedgeActive)
            {
                header << "  std::vector<StepFn> fused_eval_step_fns_;\n";
            }
            header << "  std::vector<StepFn> normal_update_step_fns_;\n";
            header << "  const std::vector<StepFn>* active_phase_fns_{};\n";
            header << "  std::unique_ptr<PhaseWorker[]> phase_workers_;\n";
            header << "  std::vector<int> phase_cpu_ids_;\n";
            header << "  std::vector<int> original_host_cpu_ids_;\n";
            header << "  std::size_t phase_worker_count_{};\n";
            header << "  std::size_t phase_host_lane_{};\n";
            header << "  unsigned phase_host_spin_us_{};\n";
            header << "  bool phase_parallel_{};\n";
            header << "  bool phase_host_participates_{};\n";
            header << "  bool phase_host_spin_infinite_{};\n";
            header << "  bool phase_worker_spin_infinite_{};\n";
            header << "  bool phase_host_spin_overridden_{};\n";
            header << "  bool phase_worker_spin_overridden_{};\n";
            if (grhSim)
            {
                header << "  bool phase_pin_threads_{};\n";
            }
            header << "  bool restore_host_affinity_{};\n";
            header << "  std::int64_t phase_workers_owner_pid_{};\n";
            if (repcutFuseLoadEpoch)
            {
                header << "  BroadcastPhaseState broadcast_phase_{};\n";
                header << "  std::uint64_t host_phase_epoch_{};\n";
            }
            if (repcutSkipEmptyUpdate)
            {
                header << "  bool host_pending_update_{};\n";
            }
            if (repcutInputSummary)
            {
                header << "  bool early_inputs_dirty_{};\n";
                header << "  bool normal_inputs_dirty_{};\n";
            }
            if (receiverPullActive)
            {
                for (const auto &pub : publisherUnits)
                {
                    header << "  struct alignas(64) " << pub.structName << " {\n";
                    header << "    bool any_changed{};\n";
                    if (bitmaskBoundaryActive)
                    {
                        const std::size_t pubOutWords =
                            std::max<std::size_t>(1u, (pub.trackedOutputCount + 63u) / 64u);
                        header << "    bool is_first_eval{};\n";
                        header << "    std::array<std::uint64_t, " << pubOutWords << "> output_change_words{};\n";
                    }
                    else
                    {
                        header << "    std::array<std::uint8_t, " << pub.trackedOutputCount << "> output_changes{};\n";
                    }
                    for (const auto &p : pub.ports)
                    {
                        header << "    " << p.desc.typeName << " " << p.fieldName << "{};\n";
                    }
                    header << "  };\n";
                    header << "  std::array<" << pub.structName << ", 2> " << pub.bankMemberName << "{};\n";
                }
                header << "  int pending_pull_bank_{-1};\n";
                header << "  int active_pull_bank_{-1};\n";
                header << "  std::size_t active_write_bank_{0};\n";
                if (bitmaskBoundaryActive)
                {
                    header << "  std::array<std::uint64_t, " << pubSenderMaskWords << "> host_published_sender_mask_{};\n";
                    header << "  std::array<std::uint64_t, " << pubSenderMaskWords << "> last_phase_published_sender_mask_{};\n";
                    header << "  std::array<std::uint64_t, " << pubSenderMaskWords << "> pending_published_sender_mask_{};\n";
                    header << "  std::array<std::uint64_t, " << pubSenderMaskWords << "> active_pull_sender_mask_{};\n";
                    header << "  bool host_published_first_eval_{false};\n";
                    header << "  bool last_phase_published_first_eval_{false};\n";
                    header << "  bool pending_published_first_eval_{false};\n";
                    header << "  bool active_pull_has_first_eval_{false};\n";
                }
            }
            header << "  std::uint64_t step_count_{};\n";
            header << "  StepTimingStats step_timing_{};\n";
            header << "  std::array<PartTimingStats, " << manifest.units.size() << "> part_timing_stats_{};\n\n";
            header << "  std::vector<std::array<PartTimingStats, " << manifest.units.size()
                   << ">> part_timing_worker_stats_{};\n\n";
            if (fastTscTiming)
            {
                header << "  WolviClock::time_point tsc_cal_steady_begin_{};\n";
                header << "  std::uint64_t tsc_cal_tick_begin_{};\n";
                header << "  mutable double cached_tsc_to_ns_{};\n\n";
            }
            if (deferNegedgeActive)
            {
                if (!negEdgeDescs.empty())
                {
                    header << "  std::array<NegUnitSyncSlot, " << evalOrder.size() << "> neg_unit_done_epoch_{};\n";
                    header << "  std::array<std::uint64_t, " << negEdgeDescs.size() << "> neg_edge_changed_epoch_{};\n";
                    for (const auto &desc : negEdgeDescs)
                    {
                        header << "  " << desc.stagingDesc.typeName << " " << desc.stagingMemberName << "{};\n";
                    }
                    header << "  std::uint64_t fused_sync_epoch_{};\n";
                }
                if (!receiverPullActive && !deferNegedgePlan.wordGuards.empty())
                {
                    header << "  std::array<std::uint64_t, " << deferNegedgePlan.wordGuards.size()
                           << "> last_pos_slice_guards_{};\n";
                }
                header << "  bool deferred_negedge_pending_{};\n";
                header << "  bool deferred_normal_inputs_dirty_{};\n";
                header << "  bool prev_step_clock_{};\n";
                header << "  std::uint64_t executed_steps_{};\n";
                for (const auto &signal : topInputs)
                {
                    header << "  " << signal.desc.typeName << " deferred_" << signal.memberName << "{};\n";
                    if (signal.originalName != deferNegedgePlan.clockTopPort)
                    {
                        header << "  " << signal.desc.typeName << " last_pos_" << signal.memberName << "{};\n";
                    }
                }
                header << "\n";
            }
            for (const auto &signal : topInputs)
            {
                header << "  " << signal.desc.typeName << " " << signal.memberName << "{};\n";
            }
            for (const auto &signal : topOutputs)
            {
                header << "  " << signal.desc.typeName << " " << signal.memberName << "{};\n";
            }
            header << "};\n\n";
            header << "#endif // " + simGuard + "\n";

            std::vector<WrapperCode::SourceFile> sources;

            std::ostringstream commonSource;
            if (grhSim)
            {
                // mremap(2) and dl_iterate_phdr(3) are GNU/Linux interfaces.
                // Define the feature-test macro before the generated header is
                // included so the declarations are visible to this TU.
                commonSource << "#ifndef _GNU_SOURCE\n#define _GNU_SOURCE 1\n#endif\n";
            }
            emitSourcePreamble(commonSource, modelTypesInOrder);
            commonSource << "#include <algorithm>\n";
            commonSource << "#include <cassert>\n";
            commonSource << "#include <cerrno>\n";
            commonSource << "#include <cstdio>\n";
            commonSource << "#include <cstdlib>\n";
            if (grhSim)
            {
                commonSource << "#include <cstring>\n";
            }
            commonSource << "#include <limits>\n";
            commonSource << "#include <sstream>\n";
            commonSource << "#include <utility>\n";
            commonSource << "#if defined(__linux__)\n";
            if (grhSim)
            {
                commonSource << "#include <link.h>\n";
                commonSource << "#include <sys/mman.h>\n";
            }
            commonSource << "#include <unistd.h>\n";
            commonSource << "#include <pthread.h>\n";
            commonSource << "#include <sched.h>\n";
            commonSource << "#endif\n";
            if (grhSim && emitPgoProbeHooks)
            {
                commonSource << "#ifdef WOLVRIX_PGO_PROBE\n";
                commonSource << "#include \"grhsim_pgo_probe_state.hpp\"\n";
                commonSource << "#endif\n";
            }
            commonSource << "\n";
            commonSource << "namespace {\n";
            if (grhSim)
            {
                // Keep this mechanism backend-local: the Verilator wrapper is
                // deliberately generated without any text remapping code.
                // The remap happens once, before the phase worker pool is
                // created.  It preserves both virtual addresses and bytes,
                // while replacing complete 2 MiB-aligned RX ranges of the
                // main executable with anonymous THP-backed pages.
                commonSource << "#if defined(__linux__)\n";
                commonSource << "constexpr std::uintptr_t wolvi_repcut_code_huge_page = 2u * 1024u * 1024u;\n";
                commonSource << "#ifndef MADV_COLLAPSE\n";
                commonSource << "constexpr int wolvi_repcut_madv_collapse = 25;\n";
                commonSource << "#else\n";
                commonSource << "constexpr int wolvi_repcut_madv_collapse = MADV_COLLAPSE;\n";
                commonSource << "#endif\n";
                commonSource << "struct WolviRepCutCodePageResult {\n";
                commonSource << "  bool mainExecutableSeen{false};\n";
                commonSource << "  bool mapped{false};\n";
                commonSource << "  std::uintptr_t begin{};\n";
                commonSource << "  std::size_t bytes{};\n";
                commonSource << "  int error{};\n";
                commonSource << "};\n\n";
                commonSource << "inline bool wolvi_repcut_code_hugepages_disabled() {\n";
                commonSource << "  const char* value = std::getenv(\"WOLVI_GRHSIM_CODE_HUGEPAGE\");\n";
                // Code-page remapping is a measurement aid. Keep it opt-in so
                // generated packages retain ordinary process/ELF semantics by
                // default; the performance runner enables it explicitly.
                commonSource << "  if (value == nullptr || *value == '\\0') return true;\n";
                commonSource << "  return std::strcmp(value, \"0\") == 0 ||\n";
                commonSource << "         std::strcmp(value, \"off\") == 0 ||\n";
                commonSource << "         std::strcmp(value, \"false\") == 0 ||\n";
                commonSource << "         std::strcmp(value, \"disable\") == 0 ||\n";
                commonSource << "         std::strcmp(value, \"native\") == 0;\n";
                commonSource << "}\n\n";
                commonSource << "inline void wolvi_repcut_unmap_code_copy(void* copy, std::size_t bytes) {\n";
                commonSource << "  if (copy != MAP_FAILED && copy != nullptr) {\n";
                commonSource << "    (void)munmap(copy, bytes);\n";
                commonSource << "  }\n";
                commonSource << "}\n\n";
                commonSource << "inline bool wolvi_repcut_map_code_range(\n";
                commonSource << "    std::uintptr_t begin, std::uintptr_t end, int* error) {\n";
                commonSource << "  const std::size_t bytes = static_cast<std::size_t>(end - begin);\n";
                commonSource << "  void* reserve = mmap(nullptr, bytes + wolvi_repcut_code_huge_page,\n";
                commonSource << "                      PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);\n";
                commonSource << "  if (reserve == MAP_FAILED) { if (error) *error = errno; return false; }\n";
                commonSource << "  const auto raw = reinterpret_cast<std::uintptr_t>(reserve);\n";
                commonSource << "  const auto aligned = (raw + wolvi_repcut_code_huge_page - 1) &\n";
                commonSource << "                      ~(wolvi_repcut_code_huge_page - 1);\n";
                commonSource << "  if (aligned > raw && munmap(reserve, aligned - raw) != 0) {\n";
                commonSource << "    if (error) *error = errno;\n";
                commonSource << "    return false;\n";
                commonSource << "  }\n";
                commonSource << "  const auto tail = raw + bytes + wolvi_repcut_code_huge_page - (aligned + bytes);\n";
                commonSource << "  if (tail != 0 && munmap(reinterpret_cast<void*>(aligned + bytes), tail) != 0) {\n";
                commonSource << "    if (error) *error = errno;\n";
                commonSource << "    (void)munmap(reinterpret_cast<void*>(aligned), bytes);\n";
                commonSource << "    return false;\n";
                commonSource << "  }\n";
                commonSource << "  void* copy = reinterpret_cast<void*>(aligned);\n";
                commonSource << "  if (madvise(copy, bytes, MADV_HUGEPAGE) != 0) {\n";
                commonSource << "    if (error) *error = errno;\n";
                commonSource << "    wolvi_repcut_unmap_code_copy(copy, bytes);\n";
                commonSource << "    return false;\n";
                commonSource << "  }\n";
                commonSource << "  std::memcpy(copy, reinterpret_cast<const void*>(begin), bytes);\n";
                commonSource << "  if (std::memcmp(copy, reinterpret_cast<const void*>(begin), bytes) != 0) {\n";
                commonSource << "    if (error) *error = EIO;\n";
                commonSource << "    wolvi_repcut_unmap_code_copy(copy, bytes);\n";
                commonSource << "    return false;\n";
                commonSource << "  }\n";
                commonSource << "  if (madvise(copy, bytes, wolvi_repcut_madv_collapse) != 0) {\n";
                commonSource << "    if (error) *error = errno;\n";
                commonSource << "    wolvi_repcut_unmap_code_copy(copy, bytes);\n";
                commonSource << "    return false;\n";
                commonSource << "  }\n";
                commonSource << "  if (mprotect(copy, bytes, PROT_READ | PROT_EXEC) != 0) {\n";
                commonSource << "    if (error) *error = errno;\n";
                commonSource << "    wolvi_repcut_unmap_code_copy(copy, bytes);\n";
                commonSource << "    return false;\n";
                commonSource << "  }\n";
                commonSource << "  void* remapped = mremap(copy, bytes, bytes, MREMAP_MAYMOVE | MREMAP_FIXED,\n";
                commonSource << "                         reinterpret_cast<void*>(begin));\n";
                commonSource << "  if (remapped == MAP_FAILED || remapped != reinterpret_cast<void*>(begin)) {\n";
                commonSource << "    if (error) *error = errno;\n";
                commonSource << "    wolvi_repcut_unmap_code_copy(copy, bytes);\n";
                commonSource << "    return false;\n";
                commonSource << "  }\n";
                commonSource << "  return true;\n";
                commonSource << "}\n\n";
                commonSource << "inline int wolvi_repcut_codepage_visit(\n";
                commonSource << "    dl_phdr_info* info, std::size_t, void* opaque) {\n";
                commonSource << "  if (info->dlpi_name != nullptr && *info->dlpi_name != '\\0') return 0;\n";
                commonSource << "  auto& result = *static_cast<WolviRepCutCodePageResult*>(opaque);\n";
                commonSource << "  for (std::size_t index = 0; index < info->dlpi_phnum; ++index) {\n";
                commonSource << "    const auto& ph = info->dlpi_phdr[index];\n";
                commonSource << "    if (ph.p_type != PT_LOAD || (ph.p_flags & (PF_R | PF_X)) != (PF_R | PF_X) ||\n";
                commonSource << "        (ph.p_flags & PF_W) != 0) continue;\n";
                commonSource << "    const auto lo = static_cast<std::uintptr_t>(info->dlpi_addr + ph.p_vaddr);\n";
                commonSource << "    const auto hi = lo + static_cast<std::uintptr_t>(ph.p_memsz);\n";
                commonSource << "    const auto begin = (lo + wolvi_repcut_code_huge_page - 1) &\n";
                commonSource << "                      ~(wolvi_repcut_code_huge_page - 1);\n";
                commonSource << "    const auto end = hi & ~(wolvi_repcut_code_huge_page - 1);\n";
                commonSource << "    if (begin >= end) continue;\n";
                commonSource << "    result.mainExecutableSeen = true;\n";
                commonSource << "    result.begin = begin;\n";
                commonSource << "    result.bytes = static_cast<std::size_t>(end - begin);\n";
                commonSource << "    result.mapped = wolvi_repcut_map_code_range(begin, end, &result.error);\n";
                commonSource << "    return 1;\n";
                commonSource << "  }\n";
                commonSource << "  return 0;\n";
                commonSource << "}\n\n";
                commonSource << "inline void wolvi_repcut_enable_code_hugepages() {\n";
                commonSource << "  static std::once_flag once;\n";
                commonSource << "  std::call_once(once, []() {\n";
                commonSource << "    if (wolvi_repcut_code_hugepages_disabled()) {\n";
                commonSource << "      std::fprintf(stderr, \"[WOLVI][codepage] disabled by WOLVI_GRHSIM_CODE_HUGEPAGE\\n\");\n";
                commonSource << "      return;\n";
                commonSource << "    }\n";
                commonSource << "    WolviRepCutCodePageResult result;\n";
                commonSource << "    (void)dl_iterate_phdr(wolvi_repcut_codepage_visit, &result);\n";
                commonSource << "    if (result.mapped) {\n";
                commonSource << "      std::fprintf(stderr, \"[WOLVI][codepage] enabled=thp bytes=%zu begin=%zx\\n\",\n";
                commonSource << "                   result.bytes, static_cast<std::size_t>(result.begin));\n";
                commonSource << "    } else if (result.mainExecutableSeen) {\n";
                commonSource << "      const int error = result.error != 0 ? result.error : EINVAL;\n";
                commonSource << "      std::fprintf(stderr, \"[WOLVI][codepage] fallback=native reason=%s\\n\", std::strerror(error));\n";
                commonSource << "    } else {\n";
                commonSource << "      std::fprintf(stderr, \"[WOLVI][codepage] fallback=native reason=no-complete-2MiB-RX-range\\n\");\n";
                commonSource << "    }\n";
                commonSource << "    std::fflush(stderr);\n";
                commonSource << "  });\n";
                commonSource << "}\n";
                commonSource << "#else\n";
                commonSource << "inline void wolvi_repcut_enable_code_hugepages() {}\n";
                commonSource << "#endif\n\n";
            }
            commonSource << "inline std::vector<int> wolvi_repcut_available_cpus() {\n";
            commonSource << "#if defined(__linux__)\n";
            commonSource << "  cpu_set_t mask;\n";
            commonSource << "  CPU_ZERO(&mask);\n";
            commonSource << "  if (sched_getaffinity(0, sizeof(mask), &mask) != 0) {\n";
            commonSource << "    return {};\n";
            commonSource << "  }\n";
            commonSource << "  std::vector<int> cpus;\n";
            commonSource << "  for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {\n";
            commonSource << "    if (CPU_ISSET(cpu, &mask)) {\n";
            commonSource << "      cpus.push_back(cpu);\n";
            commonSource << "    }\n";
            commonSource << "  }\n";
            commonSource << "  // Group CPUs by (physical_package_id, first_cpu_in_L3_domain, cpu_id) so\n";
            commonSource << "  // contiguous partition blocks (e.g. 0..7, 8..15, 16..23, 24..31) always map\n";
            commonSource << "  // onto shared L3 CCXs even on interleaved-CPU hosts, while preserving\n";
            commonSource << "  // ascending CPU order on contiguous CCX topologies.\n";
            commonSource << "  if (cpus.size() > 1) {\n";
            commonSource << "    auto readSysfsInt = [](const char* fmt, int cpu, int fallback) -> int {\n";
            commonSource << "      char path[128];\n";
            commonSource << "      std::snprintf(path, sizeof(path), fmt, cpu);\n";
            commonSource << "      if (std::FILE* fp = std::fopen(path, \"r\")) {\n";
            commonSource << "        int val = fallback;\n";
            commonSource << "        const int n = std::fscanf(fp, \"%d\", &val);\n";
            commonSource << "        std::fclose(fp);\n";
            commonSource << "        if (n == 1) return val;\n";
            commonSource << "      }\n";
            commonSource << "      return fallback;\n";
            commonSource << "    };\n";
            commonSource << "    struct CpuTopo { int cpu; int pkg; int l3; int firstCpuInL3; };\n";
            commonSource << "    std::vector<CpuTopo> topos;\n";
            commonSource << "    topos.reserve(cpus.size());\n";
            commonSource << "    for (int cpu : cpus) {\n";
            commonSource << "      const int pkg = readSysfsInt(\"/sys/devices/system/cpu/cpu%d/topology/physical_package_id\", cpu, 0);\n";
            commonSource << "      const int l3 = readSysfsInt(\"/sys/devices/system/cpu/cpu%d/cache/index3/id\", cpu, -1);\n";
            commonSource << "      topos.push_back({cpu, pkg, l3, cpu});\n";
            commonSource << "    }\n";
            commonSource << "    for (auto& t : topos) {\n";
            commonSource << "      if (t.l3 < 0) continue;\n";
            commonSource << "      for (const auto& o : topos) {\n";
            commonSource << "        if (o.pkg == t.pkg && o.l3 == t.l3 && o.cpu < t.firstCpuInL3) {\n";
            commonSource << "          t.firstCpuInL3 = o.cpu;\n";
            commonSource << "        }\n";
            commonSource << "      }\n";
            commonSource << "    }\n";
            commonSource << "    std::sort(topos.begin(), topos.end(), [](const CpuTopo& a, const CpuTopo& b) {\n";
            commonSource << "      if (a.pkg != b.pkg) return a.pkg < b.pkg;\n";
            commonSource << "      if (a.firstCpuInL3 != b.firstCpuInL3) return a.firstCpuInL3 < b.firstCpuInL3;\n";
            commonSource << "      return a.cpu < b.cpu;\n";
            commonSource << "    });\n";
            commonSource << "    for (std::size_t i = 0; i < topos.size(); ++i) cpus[i] = topos[i].cpu;\n";
            commonSource << "  }\n";
            commonSource << "  return cpus;\n";
            commonSource << "#else\n";
            commonSource << "  return {};\n";
            commonSource << "#endif\n";
            commonSource << "}\n\n";
            commonSource << "inline bool wolvi_repcut_pin_current_thread(int cpuId) {\n";
            commonSource << "#if defined(__linux__)\n";
            commonSource << "  if (cpuId < 0) {\n";
            commonSource << "    return false;\n";
            commonSource << "  }\n";
            commonSource << "  cpu_set_t mask;\n";
            commonSource << "  CPU_ZERO(&mask);\n";
            commonSource << "  CPU_SET(cpuId, &mask);\n";
            commonSource << "  return pthread_setaffinity_np(pthread_self(), sizeof(mask), &mask) == 0;\n";
            commonSource << "#else\n";
            commonSource << "  (void)cpuId;\n";
            commonSource << "  return false;\n";
            commonSource << "#endif\n";
            commonSource << "}\n\n";
            commonSource << "inline bool wolvi_repcut_set_current_thread_affinity(const std::vector<int>& cpuIds) {\n";
            commonSource << "#if defined(__linux__)\n";
            commonSource << "  if (cpuIds.empty()) {\n";
            commonSource << "    return false;\n";
            commonSource << "  }\n";
            commonSource << "  cpu_set_t mask;\n";
            commonSource << "  CPU_ZERO(&mask);\n";
            commonSource << "  for (const int cpuId : cpuIds) {\n";
            commonSource << "    if (cpuId < 0 || cpuId >= CPU_SETSIZE) {\n";
            commonSource << "      return false;\n";
            commonSource << "    }\n";
            commonSource << "    CPU_SET(cpuId, &mask);\n";
            commonSource << "  }\n";
            commonSource << "  return pthread_setaffinity_np(pthread_self(), sizeof(mask), &mask) == 0;\n";
            commonSource << "#else\n";
            commonSource << "  (void)cpuIds;\n";
            commonSource << "  return false;\n";
            commonSource << "#endif\n";
            commonSource << "}\n\n";
            commonSource << "inline void wolvi_repcut_spin_pause() noexcept {\n";
            commonSource << "#if defined(__i386__) || defined(__x86_64__)\n";
            commonSource << "  __builtin_ia32_pause();\n";
            commonSource << "#elif defined(__aarch64__)\n";
            commonSource << "  asm volatile(\"yield\");\n";
            commonSource << "#else\n";
            commonSource << "  std::this_thread::yield();\n";
            commonSource << "#endif\n";
            commonSource << "}\n\n";
            commonSource << "[[noreturn]] inline void wolvi_repcut_thread_config_error(const char* message) {\n";
            commonSource << "  std::fprintf(stderr, \"[WOLVI][thread-config] error=%s\\n\", message);\n";
            commonSource << "  std::fflush(stderr);\n";
            commonSource << "  std::abort();\n";
            commonSource << "}\n\n";
            commonSource << "inline std::size_t wolvi_repcut_requested_workers() {\n";
            commonSource << "  const char* env = std::getenv(\"XS_EMU_THREADS\");\n";
            commonSource << "  if (env == nullptr || *env == '\\0') {\n";
            commonSource << "    return 0;\n";
            commonSource << "  }\n";
            commonSource << "  for (const char* cursor = env; *cursor != '\\0'; ++cursor) {\n";
            commonSource << "    if (*cursor < '0' || *cursor > '9') {\n";
            commonSource << "      wolvi_repcut_thread_config_error(\"XS_EMU_THREADS must be an unsigned integer\");\n";
            commonSource << "    }\n";
            commonSource << "  }\n";
            commonSource << "  errno = 0;\n";
            commonSource << "  char* end = nullptr;\n";
            commonSource << "  const unsigned long long value = std::strtoull(env, &end, 10);\n";
            commonSource << "  if (errno == ERANGE || end == env || (end != nullptr && *end != '\\0') ||\n";
            commonSource << "      value > static_cast<unsigned long long>(std::numeric_limits<std::size_t>::max())) {\n";
            commonSource << "    wolvi_repcut_thread_config_error(\"XS_EMU_THREADS is out of range\");\n";
            commonSource << "  }\n";
            commonSource << "  return static_cast<std::size_t>(value);\n";
            commonSource << "}\n";
            commonSource << "\n";
            if (grhSim)
            {
                commonSource << "inline bool wolvi_repcut_pin_threads_enabled() {\n";
                commonSource << "  const char* value = std::getenv(\"WOLVI_REPCUT_PIN_THREADS\");\n";
                commonSource << "  if (value == nullptr || *value == '\\0') return false;\n";
                commonSource << "  return std::strcmp(value, \"1\") == 0 ||\n";
                commonSource << "         std::strcmp(value, \"true\") == 0 ||\n";
                commonSource << "         std::strcmp(value, \"yes\") == 0 ||\n";
                commonSource << "         std::strcmp(value, \"on\") == 0;\n";
                commonSource << "}\n\n";
            }
            commonSource << "inline std::size_t wolvi_repcut_parse_bounded_unsigned(\n";
            commonSource << "    const char* text, std::size_t maximum, const char* errorMessage) {\n";
            commonSource << "  std::size_t value = 0;\n";
            commonSource << "  for (const char* cursor = text; *cursor != '\\0'; ++cursor) {\n";
            commonSource << "    const std::size_t digit = (*cursor >= '0' && *cursor <= '9')\n";
            commonSource << "        ? static_cast<std::size_t>(*cursor - '0')\n";
            commonSource << "        : maximum + 1;\n";
            commonSource << "    if (digit > maximum || value > (maximum - digit) / 10) {\n";
            commonSource << "      wolvi_repcut_thread_config_error(errorMessage);\n";
            commonSource << "    }\n";
            commonSource << "    value = value * 10 + digit;\n";
            commonSource << "  }\n";
            commonSource << "  return value;\n";
            commonSource << "}\n\n";
            commonSource << "struct WolviRepCutWaitConfig {\n";
            commonSource << "  bool hostParticipates{false};\n";
            commonSource << "  std::size_t hostLane{0};\n";
            commonSource << "  unsigned hostSpinUs{0};\n";
            commonSource << "  bool hostSpinInfinite{false};\n";
            commonSource << "  bool workerSpinInfinite{false};\n";
            commonSource << "  bool hostSpinOverridden{false};\n";
            commonSource << "  bool workerSpinOverridden{false};\n";
            commonSource << "};\n\n";
            commonSource << "inline WolviRepCutWaitConfig wolvi_repcut_wait_config(\n";
            commonSource << "    std::size_t workerCount, std::size_t partitionCount) {\n";
            commonSource << "  WolviRepCutWaitConfig config;\n";
            commonSource << "  config.hostParticipates = workerCount >= 2 && workerCount == partitionCount;\n";
            commonSource << "  const char* hostLane = std::getenv(\"WOLVI_REPCUT_HOST_LANE\");\n";
            commonSource << "  const char* hostSpin = std::getenv(\"WOLVI_REPCUT_HOST_SPIN_US\");\n";
            commonSource << "  const char* workerSpin = std::getenv(\"WOLVI_REPCUT_WORKER_SPIN_US\");\n";
            commonSource << "  if (!config.hostParticipates) {\n";
            commonSource << "    if ((hostLane && *hostLane) || (hostSpin && *hostSpin) || (workerSpin && *workerSpin)) {\n";
            commonSource << "      wolvi_repcut_thread_config_error(\"Host lane and spin overrides require XS_EMU_THREADS to equal the repcut partition count\");\n";
            commonSource << "    }\n";
            commonSource << "    return config;\n";
            commonSource << "  }\n";
            commonSource << "  config.hostLane = std::min<std::size_t>(9, workerCount - 1);\n";
            commonSource << "  config.hostSpinInfinite = true;\n";
            commonSource << "  config.workerSpinInfinite = true;\n";
            commonSource << "  if (hostLane && *hostLane) {\n";
            commonSource << "    config.hostLane = wolvi_repcut_parse_bounded_unsigned(\n";
            commonSource << "        hostLane, workerCount - 1, \"WOLVI_REPCUT_HOST_LANE must identify a logical lane\");\n";
            commonSource << "  }\n";
            commonSource << "  if (hostSpin && *hostSpin) {\n";
            commonSource << "    config.hostSpinOverridden = true;\n";
            commonSource << "    config.hostSpinInfinite = false;\n";
            commonSource << "    if (std::string(hostSpin) == \"infinite\") {\n";
            commonSource << "      config.hostSpinInfinite = true;\n";
            commonSource << "    } else {\n";
            commonSource << "      config.hostSpinUs = static_cast<unsigned>(wolvi_repcut_parse_bounded_unsigned(\n";
            commonSource << "          hostSpin, 1000000, \"WOLVI_REPCUT_HOST_SPIN_US must be 0..1000000 or infinite\"));\n";
            commonSource << "    }\n";
            commonSource << "  }\n";
            commonSource << "  if (workerSpin && *workerSpin) {\n";
            commonSource << "    config.workerSpinOverridden = true;\n";
            commonSource << "    config.workerSpinInfinite = false;\n";
            commonSource << "    if (std::string(workerSpin) == \"infinite\") {\n";
            commonSource << "      config.workerSpinInfinite = true;\n";
            commonSource << "    } else if (std::string(workerSpin) != \"0\") {\n";
            commonSource << "      wolvi_repcut_thread_config_error(\"WOLVI_REPCUT_WORKER_SPIN_US must be 0 or infinite\");\n";
            commonSource << "    }\n";
            commonSource << "  }\n";
            commonSource << "  return config;\n";
            commonSource << "}\n\n";
            commonSource << "template <typename Values>\n";
            commonSource << "void wolvi_repcut_json_array(std::ostream& out, const Values& values) {\n";
            commonSource << "  out << '[';\n";
            commonSource << "  bool comma = false;\n";
            commonSource << "  for (const auto value : values) {\n";
            commonSource << "    if (comma) out << ',';\n";
            commonSource << "    comma = true;\n";
            commonSource << "    out << value;\n";
            commonSource << "  }\n";
            commonSource << "  out << ']';\n";
            commonSource << "}\n\n";
            commonSource << "inline void wolvi_repcut_log_runtime_config(\n";
            commonSource << "    const WolviRepCutWaitConfig& config, const std::vector<int>& cpus,\n";
            if (grhSim)
            {
                commonSource << "    std::size_t workerCount, bool pinThreads) {\n";
            }
            else
            {
                commonSource << "    std::size_t workerCount) {\n";
            }
            commonSource << "  std::vector<std::size_t> identity(workerCount);\n";
            commonSource << "  for (std::size_t lane = 0; lane < workerCount; ++lane) identity[lane] = lane;\n";
            commonSource << "  const bool hostSpins = config.hostSpinInfinite || config.hostSpinUs != 0;\n";
            commonSource << "  const char* waitPolicy = config.hostSpinInfinite && config.workerSpinInfinite\n";
            commonSource << "      ? \"all-spin\"\n";
            commonSource << "      : (hostSpins ? (config.workerSpinInfinite ? \"mixed-spin\" : \"host-spin\")\n";
            commonSource << "                   : (config.workerSpinInfinite ? \"worker-spin\" : \"condition-variable\"));\n";
            commonSource << "  std::ostringstream out;\n";
            commonSource << "  out << \"[runtime-config] {\\\"schema_version\\\":1,\\\"mode\\\":\\\"\"\n";
            commonSource << "      << (config.hostParticipates ? \"legacy-host\" : \"legacy\")\n";
            commonSource << "      << \"\\\",\\\"lanes\\\":\" << workerCount\n";
            commonSource << "      << \",\\\"background_workers\\\":\"\n";
            commonSource << "      << (config.hostParticipates ? workerCount - 1 : workerCount)\n";
            commonSource << "      << \",\\\"host_cpu\\\":\";\n";
            if (grhSim)
            {
                commonSource << "  if (config.hostParticipates && pinThreads) out << cpus.at(config.hostLane); else out << \"null\";\n";
            }
            else
            {
                commonSource << "  if (config.hostParticipates) out << cpus.at(config.hostLane); else out << \"null\";\n";
            }
            commonSource << "  out << \",\\\"host_lane\\\":\";\n";
            commonSource << "  if (config.hostParticipates) out << config.hostLane; else out << \"null\";\n";
            commonSource << "  out << \",\\\"host_participates\\\":\" << (config.hostParticipates ? \"true\" : \"false\")\n";
            commonSource << "      << \",\\\"dispatch_kind\\\":\\\"\"\n";
            commonSource << "      << (config.workerSpinInfinite ? \"per-lane-atomic-spin\" : \"per-lane-cv\") << '\"'\n";
            commonSource << "      << \",\\\"worker_cpus\\\":\";\n";
            if (grhSim)
            {
                commonSource << "  if (pinThreads) wolvi_repcut_json_array(out, cpus); else out << \"[]\";\n";
            }
            else
            {
                commonSource << "  wolvi_repcut_json_array(out, cpus);\n";
            }
            commonSource << "  out << \",\\\"worker_to_part\\\":\";\n";
            commonSource << "  wolvi_repcut_json_array(out, identity);\n";
            commonSource << "  out << \",\\\"part_cpus\\\":\";\n";
            if (grhSim)
            {
                commonSource << "  if (pinThreads) wolvi_repcut_json_array(out, cpus); else out << \"[]\";\n";
            }
            else
            {
                commonSource << "  wolvi_repcut_json_array(out, cpus);\n";
            }
            commonSource << "  out << \",\\\"update_mode\\\":\\\"" << (receiverPullActive ? "pull" : "push")
                         << "\\\",\\\"wait_policy\\\":\\\"\" << waitPolicy << '\"'\n";
            if (grhSim)
            {
                commonSource << "      << \",\\\"thread_pinning\\\":\\\"\" << (pinThreads ? \"enabled\" : \"disabled\") << '\"'\n";
            }
            commonSource << "      << \",\\\"host_spin_us\\\":\" << config.hostSpinUs\n";
            commonSource << "      << \",\\\"host_spin_infinite\\\":\" << (config.hostSpinInfinite ? \"true\" : \"false\")\n";
            commonSource << "      << \",\\\"worker_spin_infinite\\\":\" << (config.workerSpinInfinite ? \"true\" : \"false\")\n";
            commonSource << "      << \",\\\"host_spin_source\\\":\\\"\" << (config.hostSpinOverridden ? \"environment\" : \"default\") << '\"'\n";
            commonSource << "      << \",\\\"worker_spin_source\\\":\\\"\" << (config.workerSpinOverridden ? \"environment\" : \"default\") << '\"'\n";
            commonSource << "      << \",\\\"early_phases\\\":\\\"supported\\\"}\";\n";
            commonSource << "  std::fprintf(stderr, \"%s\\n\", out.str().c_str());\n";
            commonSource << "  std::fflush(stderr);\n";
            commonSource << "}\n";
            commonSource << "} // namespace\n\n";

            for (const auto &signal : constSignals)
            {
                const auto edgeIt = std::find_if(manifest.connections.begin(), manifest.connections.end(),
                                                 [&](const ManifestEdge &edge) { return edge.signal == signal.originalName; });
                const int64_t width = edgeIt != manifest.connections.end() ? edgeIt->width : 1;
                commonSource << "const " << signal.desc.typeName << " " + simClass + "::" << signal.memberName
                             << " = " << cppConstLiteral(constLiteralBySignal.at(signal.originalName), width, grhSim) << ";\n";
            }
            if (!constSignals.empty())
            {
                commonSource << "\n";
            }

            commonSource << "" + simClass + "::" + simClass + "()\n";
            if (!manifest.units.empty())
            {
                commonSource << "  : ";
                for (std::size_t i = 0; i < manifest.units.size(); ++i)
                {
                    const auto &unit = manifest.units[i];
                    const auto &unitInfo = unitInfoByInstance.at(unit.instanceName);
                    if (i != 0)
                    {
                        commonSource << ", ";
                    }
                    commonSource << unitInfo.memberName << "(std::make_unique<" << unitInfo.modelType << ">())";
                }
            }
            commonSource << " {\n";
            if (grhSim)
            {
                commonSource << "  wolvi_repcut_enable_code_hugepages();\n";
            }
            if (fastTscTiming)
            {
                commonSource << "  tsc_cal_steady_begin_ = WolviClock::now();\n";
                commonSource << "#if defined(__x86_64__)\n";
                commonSource << "  tsc_cal_tick_begin_ = __builtin_ia32_rdtsc();\n";
                commonSource << "#else\n";
                commonSource << "  tsc_cal_tick_begin_ = 0;\n";
                commonSource << "#endif\n";
                commonSource << "  cached_tsc_to_ns_ = 0.0;\n";
            }
            for (const auto &instanceName : evalOrder)
            {
                emitConstLoadsForUnit(commonSource, instanceName, 1);
            }
            commonSource << "  register_step_fns_();\n";
            commonSource << "  initialize_phase_workers_();\n";
            commonSource << "}\n\n";
            if (grhSim)
            {
                commonSource << "void " + simClass + "::init() {\n";
                for (const auto &unit : manifest.units)
                    commonSource << "  " << unitInfoByInstance.at(unit.instanceName).memberName << "->init();\n";
                for (const auto &instanceName : evalOrder)
                    emitConstLoadsForUnit(commonSource, instanceName, 1);
                for (const auto &signal : topInputs)
                    commonSource << "  " << signal.memberName << " = {};\n";
                for (const auto &signal : topOutputs)
                    commonSource << "  " << signal.memberName << " = {};\n";
                commonSource << "  step_count_ = 0;\n  step_timing_ = {};\n  part_timing_stats_ = {};\n";
                if (repcutSkipEmptyUpdate)
                {
                    commonSource << "  host_pending_update_ = false;\n";
                }
                if (repcutInputSummary)
                {
                    commonSource << "  early_inputs_dirty_ = false;\n";
                    commonSource << "  normal_inputs_dirty_ = false;\n";
                }
                if (receiverPullActive)
                {
                    commonSource << "  pending_pull_bank_ = -1;\n";
                    commonSource << "  active_pull_bank_ = -1;\n";
                    commonSource << "  active_write_bank_ = 0;\n";
                    if (bitmaskBoundaryActive)
                    {
                        commonSource << "  host_published_sender_mask_.fill(UINT64_C(0));\n";
                        commonSource << "  last_phase_published_sender_mask_.fill(UINT64_C(0));\n";
                        commonSource << "  pending_published_sender_mask_.fill(UINT64_C(0));\n";
                        commonSource << "  active_pull_sender_mask_.fill(UINT64_C(0));\n";
                        commonSource << "  host_published_first_eval_ = false;\n";
                        commonSource << "  last_phase_published_first_eval_ = false;\n";
                        commonSource << "  pending_published_first_eval_ = false;\n";
                        commonSource << "  active_pull_has_first_eval_ = false;\n";
                    }
                    for (const auto &pub : publisherUnits)
                    {
                        commonSource << "  " << pub.bankMemberName << " = {};\n";
                    }
                }
                if (deferNegedgeActive)
                {
                    commonSource << "  deferred_negedge_pending_ = false;\n";
                    commonSource << "  deferred_normal_inputs_dirty_ = false;\n";
                    commonSource << "  prev_step_clock_ = false;\n";
                    commonSource << "  executed_steps_ = 0;\n";
                    if (!negEdgeDescs.empty())
                    {
                        commonSource << "  fused_sync_epoch_ = 0;\n";
                        commonSource << "  for (auto& slot : neg_unit_done_epoch_) slot.epoch.store(0, std::memory_order_relaxed);\n";
                        commonSource << "  neg_edge_changed_epoch_.fill(0);\n";
                        for (const auto &desc : negEdgeDescs)
                        {
                            commonSource << "  " << desc.stagingMemberName << " = {};\n";
                        }
                    }
                    if (!receiverPullActive && !deferNegedgePlan.wordGuards.empty())
                    {
                        commonSource << "  last_pos_slice_guards_.fill(0);\n";
                    }
                    for (const auto &signal : topInputs)
                    {
                        commonSource << "  deferred_" << signal.memberName << " = {};\n";
                        if (signal.originalName != deferNegedgePlan.clockTopPort)
                        {
                            commonSource << "  last_pos_" << signal.memberName << " = {};\n";
                        }
                    }
                }
                if (fastTscTiming)
                {
                    commonSource << "  tsc_cal_steady_begin_ = WolviClock::now();\n";
                    commonSource << "#if defined(__x86_64__)\n";
                    commonSource << "  tsc_cal_tick_begin_ = __builtin_ia32_rdtsc();\n";
                    commonSource << "#else\n";
                    commonSource << "  tsc_cal_tick_begin_ = 0;\n";
                    commonSource << "#endif\n";
                    commonSource << "  cached_tsc_to_ns_ = 0.0;\n";
                }
                commonSource << "  for (auto& stats : part_timing_worker_stats_) stats = {};\n";
                commonSource << "}\n\n";
                commonSource << "void " + simClass + "::set_runtime_profile_enabled(bool enabled) {\n";
                for (const auto &unit : manifest.units)
                    commonSource << "  " << unitInfoByInstance.at(unit.instanceName).memberName
                                 << "->set_runtime_profile_enabled(enabled);\n";
                commonSource << "}\n\n";
                commonSource << "void " + simClass + "::dump_runtime_profile() const {\n";
                if (deferNegedgeActive)
                {
                    commonSource << "  const_cast<" << simClass << "*>(this)->flush_deferred_negedge_();\n";
                }
                for (const auto &unit : manifest.units)
                    commonSource << "  " << unitInfoByInstance.at(unit.instanceName).memberName
                                 << "->dump_runtime_profile();\n";
                commonSource << "}\n\n";
            }
            commonSource << "" + simClass + "::~" + simClass + "() {\n";
            if (deferNegedgeActive)
            {
                commonSource << "#if defined(__linux__)\n";
                commonSource << "  const bool forkedUncloned = phase_workers_ && phase_workers_owner_pid_ != 0 && static_cast<std::int64_t>(::getpid()) != phase_workers_owner_pid_;\n";
                commonSource << "#else\n";
                commonSource << "  const bool forkedUncloned = false;\n";
                commonSource << "#endif\n";
                commonSource << "  if (!forkedUncloned) {\n";
                commonSource << "    try { flush_deferred_negedge_(); } catch (...) {}\n";
                commonSource << "  }\n";
            }
            if (grhSim && emitPgoProbeHooks)
            {
                commonSource << "#ifdef WOLVRIX_PGO_PROBE\n";
                commonSource << "  {\n";
                commonSource << "    constexpr std::size_t kPgoNumParts = " << manifest.units.size() << "u;\n";
                commonSource << "    std::vector<double> evalMs(kPgoNumParts, 0.0);\n";
                commonSource << "    std::vector<double> inMs(kPgoNumParts, 0.0);\n";
                commonSource << "    std::vector<double> updMs(kPgoNumParts, 0.0);\n";
                commonSource << "    for (std::size_t p = 0; p < kPgoNumParts; ++p) {\n";
                commonSource << "      const auto st = collect_part_timing_stats_(p);\n";
                commonSource << "      evalMs[p] = static_cast<double>(st.eval_ns) / 1.0e6;\n";
                commonSource << "      inMs[p] = static_cast<double>(st.input_apply_ns) / 1.0e6;\n";
                commonSource << "      updMs[p] = static_cast<double>(st.update_push_ns) / 1.0e6;\n";
                commonSource << "    }\n";
                commonSource << "    grhsim_pgo_probe::dump_raw_counts(evalMs.data(), inMs.data(), updMs.data());\n";
                commonSource << "  }\n";
                commonSource << "#endif\n";
            }
            commonSource << "  report_step_timing_();\n";
            commonSource << "  report_part_timing_();\n";
            commonSource << "  dump_timing_jsonl_();\n";
            commonSource << "  shutdown_phase_workers_();\n";
            commonSource << "}\n\n";
            commonSource << "void " + simClass + "::flush_deferred_step() {\n";
            if (deferNegedgeActive)
            {
                commonSource << "  flush_deferred_negedge_();\n";
            }
            commonSource << "}\n\n";
            commonSource << "void " + simClass + "::at_clone() {\n";
            commonSource << "  shutdown_phase_workers_();\n";
            commonSource << "  initialize_phase_workers_();\n";
            if (deferNegedgeActive)
            {
                commonSource << "  flush_deferred_negedge_();\n";
            }
            commonSource << "}\n\n";
            commonSource << "void " + simClass + "::register_step_fns_() {\n";
            commonSource << "  load_step_fns_.reserve(" << loadMethods.size() << ");\n";
            for (const auto &method : loadMethods)
            {
                commonSource << "  load_step_fns_.push_back(&" + simClass + "::" << method.methodName
                             << ");\n";
            }
            const std::size_t earlyEvalMethodCount = static_cast<std::size_t>(std::count_if(
                evalMethods.begin(), evalMethods.end(), [](const PhaseMethodDef &method) {
                    return method.phase == ManifestUnit::Phase::Early;
                }));
            const std::size_t normalEvalMethodCount = evalMethods.size() - earlyEvalMethodCount;
            const std::size_t earlyUpdateMethodCount = static_cast<std::size_t>(std::count_if(
                updateMethods.begin(), updateMethods.end(), [](const PhaseMethodDef &method) {
                    return method.phase == ManifestUnit::Phase::Early;
                }));
            const std::size_t normalUpdateMethodCount = updateMethods.size() - earlyUpdateMethodCount;
            commonSource << "  early_eval_step_fns_.reserve(" << earlyEvalMethodCount << ");\n";
            commonSource << "  normal_eval_step_fns_.reserve(" << normalEvalMethodCount << ");\n";
            for (const auto &method : evalMethods)
            {
                commonSource << "  "
                             << (method.phase == ManifestUnit::Phase::Early ? "early_eval_step_fns_"
                                                                           : "normal_eval_step_fns_")
                             << ".push_back(&" + simClass + "::" << method.methodName
                             << ");\n";
            }
            if (deferNegedgeActive)
            {
                commonSource << "  fused_eval_step_fns_.reserve(" << fusedEvalMethods.size() << ");\n";
                for (const auto &method : fusedEvalMethods)
                {
                    commonSource << "  fused_eval_step_fns_.push_back(&" + simClass + "::" << method.methodName
                                 << ");\n";
                }
            }
            commonSource << "  early_update_step_fns_.reserve(" << earlyUpdateMethodCount << ");\n";
            commonSource << "  normal_update_step_fns_.reserve(" << normalUpdateMethodCount << ");\n";
            for (const auto &method : updateMethods)
            {
                commonSource << "  "
                             << (method.phase == ManifestUnit::Phase::Early ? "early_update_step_fns_"
                                                                           : "normal_update_step_fns_")
                             << ".push_back(&" + simClass + "::" << method.methodName
                             << ");\n";
            }
            commonSource << "}\n\n";
            commonSource << "void " + simClass + "::initialize_phase_workers_() {\n";
            commonSource << "#if defined(__linux__)\n";
            commonSource << "  phase_workers_owner_pid_ = static_cast<std::int64_t>(::getpid());\n";
            commonSource << "#endif\n";
            commonSource << "  const std::size_t requestedWorkers = wolvi_repcut_requested_workers();\n";
            commonSource << "  const std::size_t maxParallelFns = std::max({early_eval_step_fns_.size(), early_update_step_fns_.size(), normal_eval_step_fns_.size(), normal_update_step_fns_.size()});\n";
            commonSource << "  if (requestedWorkers > " << manifest.units.size() << ") {\n";
            commonSource << "    wolvi_repcut_thread_config_error(\"XS_EMU_THREADS must not exceed repcut partition count\");\n";
            commonSource << "  }\n";
            commonSource << "  const auto waitConfig = wolvi_repcut_wait_config(requestedWorkers, "
                         << manifest.units.size() << ");\n";
            commonSource << "  if (requestedWorkers != 0 && requestedWorkers > maxParallelFns && !waitConfig.hostParticipates) {\n";
            commonSource << "    wolvi_repcut_thread_config_error(\"XS_EMU_THREADS must not exceed largest phase task count\");\n";
            commonSource << "  }\n";
            if (grhSim)
            {
                commonSource << "  phase_pin_threads_ = wolvi_repcut_pin_threads_enabled();\n";
                commonSource << "  phase_cpu_ids_ = phase_pin_threads_ ? wolvi_repcut_available_cpus() : std::vector<int>{};\n";
            }
            else
            {
                commonSource << "  phase_cpu_ids_ = wolvi_repcut_available_cpus();\n";
            }
            commonSource << "  const std::size_t availableCpuCount = phase_cpu_ids_.size();\n";
            commonSource << "  if (requestedWorkers < 2) {\n";
            commonSource << "    std::fprintf(stderr, \"[WOLVI][thread-config] requested=%zu effective=1 max_parallel=%zu available_cpus=%zu\\n\", requestedWorkers, maxParallelFns, availableCpuCount);\n";
            commonSource << "    phase_cpu_ids_.clear();\n";
            commonSource << "    return;\n";
            commonSource << "  }\n";
            if (grhSim)
            {
                commonSource << "  if (phase_pin_threads_ && requestedWorkers > availableCpuCount) {\n";
            }
            else
            {
                commonSource << "  if (requestedWorkers > availableCpuCount) {\n";
            }
            commonSource << "    wolvi_repcut_thread_config_error(\"XS_EMU_THREADS must not exceed available CPU count\");\n";
            commonSource << "  }\n";
            commonSource << "  phase_worker_count_ = requestedWorkers;\n";
            commonSource << "  phase_host_participates_ = waitConfig.hostParticipates;\n";
            commonSource << "  phase_host_lane_ = waitConfig.hostLane;\n";
            commonSource << "  phase_host_spin_us_ = waitConfig.hostSpinUs;\n";
            commonSource << "  phase_host_spin_infinite_ = waitConfig.hostSpinInfinite;\n";
            commonSource << "  phase_worker_spin_infinite_ = waitConfig.workerSpinInfinite;\n";
            commonSource << "  phase_host_spin_overridden_ = waitConfig.hostSpinOverridden;\n";
            commonSource << "  phase_worker_spin_overridden_ = waitConfig.workerSpinOverridden;\n";
            if (grhSim)
            {
                commonSource << "  if (phase_pin_threads_) {\n";
                commonSource << "    original_host_cpu_ids_ = phase_cpu_ids_;\n";
                commonSource << "    phase_cpu_ids_.resize(phase_worker_count_);\n";
                commonSource << "  }\n";
            }
            else
            {
                commonSource << "  original_host_cpu_ids_ = phase_cpu_ids_;\n";
                commonSource << "  phase_cpu_ids_.resize(phase_worker_count_);\n";
            }
            commonSource << "  std::fprintf(stderr, \"[WOLVI][thread-config] requested=%zu effective=%zu max_parallel=%zu available_cpus=%zu\\n\", requestedWorkers, phase_worker_count_, maxParallelFns, availableCpuCount);\n";
            commonSource << "  part_timing_worker_stats_.assign(phase_worker_count_, {});\n";
            commonSource << "  phase_workers_ = std::make_unique<PhaseWorker[]>(phase_worker_count_);\n";
            commonSource << "  try {\n";
            commonSource << "    for (std::size_t workerIndex = 0; workerIndex < phase_worker_count_; ++workerIndex) {\n";
            commonSource << "      if (phase_host_participates_ && workerIndex == phase_host_lane_) {\n";
            commonSource << "        continue;\n";
            commonSource << "      }\n";
            commonSource << "      phase_workers_[workerIndex].thread = std::thread([this, workerIndex]() {\n";
            commonSource << "        auto& worker = phase_workers_[workerIndex];\n";
            commonSource << "        try {\n";
            if (grhSim)
            {
                commonSource << "          if (phase_pin_threads_ && !wolvi_repcut_pin_current_thread(phase_cpu_ids_.at(workerIndex))) {\n";
            }
            else
            {
                commonSource << "          if (!wolvi_repcut_pin_current_thread(phase_cpu_ids_.at(workerIndex))) {\n";
            }
            commonSource << "            throw std::runtime_error(\"failed to pin phase worker lane \" + std::to_string(workerIndex));\n";
            commonSource << "          }\n";
            commonSource << "        } catch (...) {\n";
            commonSource << "          worker.error = std::current_exception();\n";
            commonSource << "        }\n";
            commonSource << "        {\n";
            commonSource << "          std::lock_guard<std::mutex> lock(worker.mutex);\n";
            commonSource << "          worker.completed = true;\n";
            commonSource << "        }\n";
            commonSource << "        worker.cv.notify_one();\n";
            commonSource << "        if (worker.error) {\n";
            commonSource << "          return;\n";
            commonSource << "        }\n";
            commonSource << "        phase_worker_loop_(workerIndex);\n";
            commonSource << "      });\n";
            commonSource << "    }\n";
            commonSource << "    for (std::size_t workerIndex = 0; workerIndex < phase_worker_count_; ++workerIndex) {\n";
            commonSource << "      if (phase_host_participates_ && workerIndex == phase_host_lane_) {\n";
            commonSource << "        continue;\n";
            commonSource << "      }\n";
            commonSource << "      auto& worker = phase_workers_[workerIndex];\n";
            commonSource << "      std::unique_lock<std::mutex> lock(worker.mutex);\n";
            commonSource << "      worker.cv.wait(lock, [&worker]() { return worker.completed; });\n";
            commonSource << "      worker.completed = false;\n";
            commonSource << "      if (worker.error) {\n";
            commonSource << "        std::rethrow_exception(worker.error);\n";
            commonSource << "      }\n";
            commonSource << "    }\n";
            if (grhSim)
            {
                commonSource << "    if (phase_host_participates_ && phase_pin_threads_) {\n";
            }
            else
            {
                commonSource << "    if (phase_host_participates_) {\n";
            }
            commonSource << "      if (!wolvi_repcut_pin_current_thread(phase_cpu_ids_.at(phase_host_lane_))) {\n";
            commonSource << "        throw std::runtime_error(\"failed to pin participating Host lane \" + std::to_string(phase_host_lane_));\n";
            commonSource << "      }\n";
            commonSource << "      restore_host_affinity_ = true;\n";
            commonSource << "    }\n";
            if (grhSim)
            {
                commonSource << "    wolvi_repcut_log_runtime_config(waitConfig, phase_cpu_ids_, phase_worker_count_, phase_pin_threads_);\n";
            }
            else
            {
                commonSource << "    wolvi_repcut_log_runtime_config(waitConfig, phase_cpu_ids_, phase_worker_count_);\n";
            }
            commonSource << "    phase_parallel_ = true;\n";
            commonSource << "  } catch (...) {\n";
            commonSource << "    shutdown_phase_workers_();\n";
            commonSource << "    throw;\n";
            commonSource << "  }\n";
            commonSource << "}\n\n";
            commonSource << "void " + simClass + "::shutdown_phase_workers_() {\n";
            commonSource << "  if (phase_workers_) {\n";
            commonSource << "#if defined(__linux__)\n";
            commonSource << "    if (phase_workers_owner_pid_ != 0 && static_cast<std::int64_t>(::getpid()) != phase_workers_owner_pid_) {\n";
            commonSource << "      (void)phase_workers_.release();\n";
            commonSource << "      restore_host_affinity_ = false;\n";
            commonSource << "    } else\n";
            commonSource << "#endif\n";
            commonSource << "    {\n";
            if (repcutFuseLoadEpoch)
            {
                commonSource << "      broadcast_phase_.epoch.store(std::numeric_limits<std::uint64_t>::max(), std::memory_order_release);\n";
            }
            commonSource << "      for (std::size_t workerIndex = 0; workerIndex < phase_worker_count_; ++workerIndex) {\n";
            commonSource << "        auto &worker = phase_workers_[workerIndex];\n";
            commonSource << "        if (!worker.thread.joinable()) {\n";
            commonSource << "          continue;\n";
            commonSource << "        }\n";
            commonSource << "        {\n";
            commonSource << "          std::lock_guard<std::mutex> lock(worker.mutex);\n";
            commonSource << "          worker.stop = true;\n";
            commonSource << "          worker.hasWork = true;\n";
            commonSource << "          worker.stopFast.store(true, std::memory_order_release);\n";
            commonSource << "          worker.workFast.store(true, std::memory_order_release);\n";
            commonSource << "        }\n";
            commonSource << "        worker.cv.notify_one();\n";
            commonSource << "      }\n";
            commonSource << "      for (std::size_t workerIndex = 0; workerIndex < phase_worker_count_; ++workerIndex) {\n";
            commonSource << "        auto &worker = phase_workers_[workerIndex];\n";
            commonSource << "        if (worker.thread.joinable()) {\n";
            commonSource << "          worker.thread.join();\n";
            commonSource << "        }\n";
            commonSource << "      }\n";
            commonSource << "    }\n";
            commonSource << "  }\n";
            commonSource << "  phase_workers_.reset();\n";
            commonSource << "  active_phase_fns_ = nullptr;\n";
            commonSource << "  phase_workers_owner_pid_ = 0;\n";
            if (repcutFuseLoadEpoch)
            {
                commonSource << "  broadcast_phase_.epoch.store(0, std::memory_order_relaxed);\n";
                commonSource << "  broadcast_phase_.fns = nullptr;\n";
                commonSource << "  host_phase_epoch_ = 0;\n";
            }
            commonSource << "  if (restore_host_affinity_) {\n";
            commonSource << "    if (!wolvi_repcut_set_current_thread_affinity(original_host_cpu_ids_)) {\n";
            commonSource << "      wolvi_repcut_thread_config_error(\"failed to restore Host affinity\");\n";
            commonSource << "    }\n";
            commonSource << "    restore_host_affinity_ = false;\n";
            commonSource << "  }\n";
            commonSource << "  part_timing_worker_stats_.clear();\n";
            commonSource << "  phase_cpu_ids_.clear();\n";
            commonSource << "  original_host_cpu_ids_.clear();\n";
            commonSource << "  phase_worker_count_ = 0;\n";
            commonSource << "  phase_host_lane_ = 0;\n";
            commonSource << "  phase_host_spin_us_ = 0;\n";
            commonSource << "  phase_parallel_ = false;\n";
            commonSource << "  phase_host_participates_ = false;\n";
            commonSource << "  phase_host_spin_infinite_ = false;\n";
            commonSource << "  phase_worker_spin_infinite_ = false;\n";
            commonSource << "  phase_host_spin_overridden_ = false;\n";
            commonSource << "  phase_worker_spin_overridden_ = false;\n";
            if (grhSim)
            {
                commonSource << "  phase_pin_threads_ = false;\n";
            }
            commonSource << "}\n\n";
            commonSource << "void " + simClass + "::phase_worker_loop_(std::size_t workerIndex) {\n";
            commonSource << "  auto &worker = phase_workers_[workerIndex];\n";
            if (repcutFuseLoadEpoch)
            {
                commonSource << "  std::uint64_t expectedEpoch = 1;\n";
            }
            commonSource << "  while (true) {\n";
            if (repcutFuseLoadEpoch)
            {
                commonSource << "    if (phase_host_spin_infinite_ && phase_worker_spin_infinite_) {\n";
                commonSource << "      std::uint64_t seenEpoch = broadcast_phase_.epoch.load(std::memory_order_acquire);\n";
                commonSource << "      while (seenEpoch < expectedEpoch) {\n";
                commonSource << "        wolvi_repcut_spin_pause();\n";
                commonSource << "        seenEpoch = broadcast_phase_.epoch.load(std::memory_order_acquire);\n";
                commonSource << "      }\n";
                commonSource << "      if (seenEpoch == std::numeric_limits<std::uint64_t>::max()) {\n";
                commonSource << "        return;\n";
                commonSource << "      }\n";
                commonSource << "      expectedEpoch = seenEpoch + 1;\n";
                commonSource << "      try {\n";
                commonSource << "        const auto* phaseFns = broadcast_phase_.fns;\n";
                commonSource << "        if (phaseFns != nullptr) {\n";
                commonSource << "          run_phase_batch_(*phaseFns, workerIndex, phase_worker_count_);\n";
                commonSource << "        }\n";
                commonSource << "      } catch (...) {\n";
                commonSource << "        worker.error = std::current_exception();\n";
                commonSource << "        worker.hasError.store(true, std::memory_order_relaxed);\n";
                commonSource << "      }\n";
                commonSource << "      worker.completedEpoch.store(seenEpoch, std::memory_order_release);\n";
                commonSource << "      continue;\n";
                commonSource << "    }\n";
            }
            commonSource << "    if (phase_worker_spin_infinite_) {\n";
            commonSource << "      while (!worker.stopFast.load(std::memory_order_acquire) &&\n";
            commonSource << "             !worker.workFast.load(std::memory_order_acquire)) {\n";
            commonSource << "        wolvi_repcut_spin_pause();\n";
            commonSource << "      }\n";
            commonSource << "      if (worker.stopFast.load(std::memory_order_acquire)) {\n";
            commonSource << "        return;\n";
            commonSource << "      }\n";
            commonSource << "      worker.workFast.store(false, std::memory_order_relaxed);\n";
            commonSource << "      try {\n";
            commonSource << "        const auto* phaseFns = active_phase_fns_;\n";
            commonSource << "        if (phaseFns != nullptr) {\n";
            commonSource << "          run_phase_batch_(*phaseFns, workerIndex, phase_worker_count_);\n";
            commonSource << "        }\n";
            commonSource << "      } catch (...) {\n";
            commonSource << "        worker.error = std::current_exception();\n";
            commonSource << "      }\n";
            commonSource << "      if (phase_host_spin_infinite_ && phase_worker_spin_infinite_) {\n";
            commonSource << "        worker.completedFast.store(true, std::memory_order_release);\n";
            commonSource << "      } else {\n";
            commonSource << "        {\n";
            commonSource << "          std::lock_guard<std::mutex> lock(worker.mutex);\n";
            commonSource << "          worker.completed = true;\n";
            commonSource << "          worker.completedFast.store(true, std::memory_order_release);\n";
            commonSource << "        }\n";
            commonSource << "        worker.cv.notify_one();\n";
            commonSource << "      }\n";
            commonSource << "      continue;\n";
            commonSource << "    }\n";
            commonSource << "    std::unique_lock<std::mutex> lock(worker.mutex);\n";
            commonSource << "    worker.cv.wait(lock, [&worker]() { return worker.stop || worker.hasWork; });\n";
            commonSource << "    if (worker.stop) {\n";
            commonSource << "      return;\n";
            commonSource << "    }\n";
            commonSource << "    worker.hasWork = false;\n";
            commonSource << "    const auto* phaseFns = active_phase_fns_;\n";
            commonSource << "    lock.unlock();\n";
            commonSource << "    try {\n";
            commonSource << "      if (phaseFns != nullptr) {\n";
            commonSource << "        run_phase_batch_(*phaseFns, workerIndex, phase_worker_count_);\n";
            commonSource << "      }\n";
            commonSource << "    } catch (...) {\n";
            commonSource << "      worker.error = std::current_exception();\n";
            commonSource << "    }\n";
            commonSource << "    lock.lock();\n";
            commonSource << "    worker.completed = true;\n";
            commonSource << "    worker.completedFast.store(true, std::memory_order_release);\n";
            commonSource << "    lock.unlock();\n";
            commonSource << "    worker.cv.notify_one();\n";
            commonSource << "  }\n";
            commonSource << "}\n\n";
            commonSource << "void " + simClass + "::run_host_phase_(const std::vector<StepFn>& phaseFns) {\n";
            commonSource << "  for (const auto stepFn : phaseFns) {\n";
            commonSource << "    (this->*stepFn)(0);\n";
            commonSource << "  }\n";
            commonSource << "}\n\n";
            commonSource << "void " + simClass + "::run_phase_batch_(const std::vector<StepFn>& phaseFns,\n";
            commonSource << "                                            std::size_t workerIndex,\n";
            commonSource << "                                            std::size_t workerCount) {\n";
            if (repcutSkipEmptyUpdate)
            {
                commonSource << "  if (phase_parallel_) {\n";
                commonSource << "    phase_workers_[workerIndex].hasPendingUpdate = false;\n";
                if (bitmaskBoundaryActive)
                {
                    commonSource << "    phase_workers_[workerIndex].publishedSenderMask.fill(UINT64_C(0));\n";
                    commonSource << "    phase_workers_[workerIndex].publishedFirstEval = false;\n";
                }
                commonSource << "  }\n";
            }
            commonSource << "  if (workerCount == 0 || phaseFns.empty()) {\n";
            commonSource << "    return;\n";
            commonSource << "  }\n";
            if (retainBroadcast)
            {
                commonSource << "  if (phaseFns.size() == workerCount) {\n"
                             << "    (this->*phaseFns[workerIndex])(workerIndex);\n"
                             << "    return;\n"
                             << "  }\n";
            }
            commonSource << "  const std::size_t begin = phaseFns.size() * workerIndex / workerCount;\n";
            commonSource << "  const std::size_t end = phaseFns.size() * (workerIndex + 1) / workerCount;\n";
            commonSource << "  for (std::size_t index = begin; index < end; ++index) {\n";
            commonSource << "    (this->*phaseFns[index])(workerIndex);\n";
            commonSource << "  }\n";
            commonSource << "}\n\n";
            commonSource << (repcutSkipEmptyUpdate ? "bool " : "void ") + simClass + "::run_phase_workers_(const std::vector<StepFn>& phaseFns) {\n";
            commonSource << "  if (phaseFns.empty()) {\n";
            if (bitmaskBoundaryActive)
            {
                commonSource << "    last_phase_published_sender_mask_.fill(UINT64_C(0));\n";
                commonSource << "    last_phase_published_first_eval_ = false;\n";
            }
            commonSource << "    return" << (repcutSkipEmptyUpdate ? " false" : "") << ";\n";
            commonSource << "  }\n";
            commonSource << "  if (!phase_parallel_) {\n";
            if (repcutSkipEmptyUpdate)
            {
                commonSource << "    host_pending_update_ = false;\n";
                if (bitmaskBoundaryActive)
                {
                    commonSource << "    host_published_sender_mask_.fill(UINT64_C(0));\n";
                    commonSource << "    host_published_first_eval_ = false;\n";
                }
            }
            commonSource << "    run_phase_batch_(phaseFns, 0, 1);\n";
            if (bitmaskBoundaryActive)
            {
                commonSource << "    last_phase_published_sender_mask_ = host_published_sender_mask_;\n";
                commonSource << "    last_phase_published_first_eval_ = host_published_first_eval_;\n";
            }
            commonSource << "    return" << (repcutSkipEmptyUpdate ? " host_pending_update_" : "") << ";\n";
            commonSource << "  }\n";
            if (repcutFuseLoadEpoch)
            {
                commonSource << "  if (phase_host_spin_infinite_ && phase_worker_spin_infinite_) {\n";
                commonSource << "    try {\n";
                commonSource << "      const std::uint64_t epoch = ++host_phase_epoch_;\n";
                commonSource << "      broadcast_phase_.fns = &phaseFns;\n";
                commonSource << "      broadcast_phase_.epoch.store(epoch, std::memory_order_release);\n";
                commonSource << "      std::exception_ptr hostError;\n";
                commonSource << "      if (phase_host_participates_) {\n";
                commonSource << "        try {\n";
                commonSource << "          run_phase_batch_(phaseFns, phase_host_lane_, phase_worker_count_);\n";
                commonSource << "        } catch (...) {\n";
                commonSource << "          hostError = std::current_exception();\n";
                commonSource << "        }\n";
                commonSource << "      }\n";
                commonSource << "      std::exception_ptr workerError;\n";
                if (repcutSkipEmptyUpdate)
                {
                    commonSource << "      bool anyPendingUpdate = phase_host_participates_ ? phase_workers_[phase_host_lane_].hasPendingUpdate : false;\n";
                    if (bitmaskBoundaryActive)
                    {
                        commonSource << "      std::array<std::uint64_t, " << pubSenderMaskWords
                                     << "> aggPubMask = (phase_host_participates_ && anyPendingUpdate) ? phase_workers_[phase_host_lane_].publishedSenderMask : std::array<std::uint64_t, "
                                     << pubSenderMaskWords << ">{};\n";
                        commonSource << "      bool aggFirstEval = (phase_host_participates_ && anyPendingUpdate) ? phase_workers_[phase_host_lane_].publishedFirstEval : false;\n";
                    }
                }
                commonSource << "      for (std::size_t workerIndex = 0; workerIndex < phase_worker_count_; ++workerIndex) {\n";
                commonSource << "        if (phase_host_participates_ && workerIndex == phase_host_lane_) {\n";
                commonSource << "          continue;\n";
                commonSource << "        }\n";
                commonSource << "        auto &worker = phase_workers_[workerIndex];\n";
                commonSource << "        while (worker.completedEpoch.load(std::memory_order_acquire) != epoch) {\n";
                commonSource << "          wolvi_repcut_spin_pause();\n";
                commonSource << "        }\n";
                if (repcutSkipEmptyUpdate)
                {
                    commonSource << "        if (worker.hasPendingUpdate) {\n";
                    commonSource << "          anyPendingUpdate = true;\n";
                    if (bitmaskBoundaryActive)
                    {
                        for (std::size_t sw = 0; sw < pubSenderMaskWords; ++sw)
                        {
                            commonSource << "          aggPubMask[" << sw << "u] |= worker.publishedSenderMask[" << sw << "u];\n";
                        }
                        commonSource << "          if (worker.publishedFirstEval) [[unlikely]] aggFirstEval = true;\n";
                    }
                    commonSource << "        }\n";
                }
                commonSource << "        if (worker.hasError.load(std::memory_order_relaxed)) {\n";
                commonSource << "          if (!workerError) {\n";
                commonSource << "            workerError = worker.error;\n";
                commonSource << "          }\n";
                commonSource << "          worker.error = nullptr;\n";
                commonSource << "          worker.hasError.store(false, std::memory_order_relaxed);\n";
                commonSource << "        }\n";
                commonSource << "      }\n";
                // The host overwrites fns before publishing the next epoch. Workers
                // wait for that release before reading it again. Shutdown publishes
                // a sentinel without reading fns, then clears it after joining.
                if (!retainBroadcast)
                {
                    commonSource << "      broadcast_phase_.fns = nullptr;\n";
                }
                if (bitmaskBoundaryActive)
                {
                    commonSource << "      last_phase_published_sender_mask_ = aggPubMask;\n";
                    commonSource << "      last_phase_published_first_eval_ = aggFirstEval;\n";
                }
                commonSource << "      if (hostError) {\n";
                commonSource << "        std::rethrow_exception(hostError);\n";
                commonSource << "      }\n";
                commonSource << "      if (workerError) {\n";
                commonSource << "        std::rethrow_exception(workerError);\n";
                commonSource << "      }\n";
                commonSource << "      return" << (repcutSkipEmptyUpdate ? " anyPendingUpdate" : "") << ";\n";
                commonSource << "    } catch (...) {\n";
                commonSource << "      broadcast_phase_.fns = nullptr;\n";
                commonSource << "      shutdown_phase_workers_();\n";
                commonSource << "      throw;\n";
                commonSource << "    }\n";
                commonSource << "  }\n";
            }
            commonSource << "  active_phase_fns_ = &phaseFns;\n";
            commonSource << "  try {\n";
            commonSource << "    for (std::size_t workerIndex = 0; workerIndex < phase_worker_count_; ++workerIndex) {\n";
            commonSource << "      if (phase_host_participates_ && workerIndex == phase_host_lane_) {\n";
            commonSource << "        continue;\n";
            commonSource << "      }\n";
            commonSource << "      auto &worker = phase_workers_[workerIndex];\n";
            commonSource << "      if (phase_host_spin_infinite_ && phase_worker_spin_infinite_) {\n";
            commonSource << "        // Startup or the previous completion already synchronized this worker.\n";
            commonSource << "        // The next workFast release publishes the error reset.\n";
            commonSource << "        worker.error = nullptr;\n";
            commonSource << "      } else {\n";
            commonSource << "        std::lock_guard<std::mutex> lock(worker.mutex);\n";
            commonSource << "        worker.error = nullptr;\n";
            commonSource << "        // A spinning worker may still signal a Host waiting on the CV.\n";
            commonSource << "        if (phase_worker_spin_infinite_) {\n";
            commonSource << "          worker.completed = false;\n";
            commonSource << "        }\n";
            commonSource << "      }\n";
            commonSource << "      worker.completedFast.store(false, std::memory_order_relaxed);\n";
            commonSource << "      if (phase_worker_spin_infinite_) {\n";
            commonSource << "        worker.workFast.store(true, std::memory_order_release);\n";
            commonSource << "      } else {\n";
            commonSource << "        {\n";
            commonSource << "          std::lock_guard<std::mutex> lock(worker.mutex);\n";
            commonSource << "          worker.completed = false;\n";
            commonSource << "          worker.hasWork = true;\n";
            commonSource << "        }\n";
            commonSource << "        worker.cv.notify_one();\n";
            commonSource << "      }\n";
            commonSource << "    }\n";
            commonSource << "    std::exception_ptr hostError;\n";
            commonSource << "    if (phase_host_participates_) {\n";
            commonSource << "      try {\n";
            commonSource << "        run_phase_batch_(phaseFns, phase_host_lane_, phase_worker_count_);\n";
            commonSource << "      } catch (...) {\n";
            commonSource << "        hostError = std::current_exception();\n";
            commonSource << "      }\n";
            commonSource << "    }\n";
            commonSource << "    std::exception_ptr workerError;\n";
            if (repcutSkipEmptyUpdate)
            {
                commonSource << "    bool anyPendingUpdate = phase_host_participates_ ? phase_workers_[phase_host_lane_].hasPendingUpdate : false;\n";
                if (bitmaskBoundaryActive)
                {
                    commonSource << "    std::array<std::uint64_t, " << pubSenderMaskWords
                                 << "> aggPubMask = (phase_host_participates_ && anyPendingUpdate) ? phase_workers_[phase_host_lane_].publishedSenderMask : std::array<std::uint64_t, "
                                 << pubSenderMaskWords << ">{};\n";
                    commonSource << "    bool aggFirstEval = (phase_host_participates_ && anyPendingUpdate) ? phase_workers_[phase_host_lane_].publishedFirstEval : false;\n";
                }
            }
            commonSource << "    for (std::size_t workerIndex = 0; workerIndex < phase_worker_count_; ++workerIndex) {\n";
            commonSource << "      if (phase_host_participates_ && workerIndex == phase_host_lane_) {\n";
            commonSource << "        continue;\n";
            commonSource << "      }\n";
            commonSource << "      auto &worker = phase_workers_[workerIndex];\n";
            commonSource << "      bool completed = worker.completedFast.load(std::memory_order_acquire);\n";
            commonSource << "      if (!completed && phase_host_participates_ &&\n";
            commonSource << "          (phase_host_spin_infinite_ || phase_host_spin_us_ != 0)) {\n";
            commonSource << "        const auto deadline = WolviClock::now() + std::chrono::microseconds(phase_host_spin_us_);\n";
            commonSource << "        unsigned spins = 0;\n";
            commonSource << "        do {\n";
            commonSource << "          wolvi_repcut_spin_pause();\n";
            commonSource << "          completed = worker.completedFast.load(std::memory_order_acquire);\n";
            commonSource << "          if (!phase_host_spin_infinite_ && ((++spins & 31U) == 0) &&\n";
            commonSource << "              WolviClock::now() >= deadline) {\n";
            commonSource << "            break;\n";
            commonSource << "          }\n";
            commonSource << "        } while (!completed);\n";
            commonSource << "      }\n";
            commonSource << "      if (!completed) {\n";
            commonSource << "        std::unique_lock<std::mutex> lock(worker.mutex);\n";
            commonSource << "        worker.cv.wait(lock, [&worker]() { return worker.completed; });\n";
            commonSource << "      }\n";
            if (repcutSkipEmptyUpdate)
            {
                commonSource << "      if (worker.hasPendingUpdate) {\n";
                commonSource << "        anyPendingUpdate = true;\n";
                if (bitmaskBoundaryActive)
                {
                    for (std::size_t sw = 0; sw < pubSenderMaskWords; ++sw)
                    {
                        commonSource << "        aggPubMask[" << sw << "u] |= worker.publishedSenderMask[" << sw << "u];\n";
                    }
                    commonSource << "        if (worker.publishedFirstEval) [[unlikely]] aggFirstEval = true;\n";
                }
                commonSource << "      }\n";
            }
            commonSource << "      if (!workerError && worker.error) {\n";
            commonSource << "        workerError = worker.error;\n";
            commonSource << "      }\n";
            commonSource << "    }\n";
            commonSource << "    active_phase_fns_ = nullptr;\n";
            if (bitmaskBoundaryActive)
            {
                commonSource << "    last_phase_published_sender_mask_ = aggPubMask;\n";
                commonSource << "    last_phase_published_first_eval_ = aggFirstEval;\n";
            }
            commonSource << "    if (hostError) {\n";
            commonSource << "      std::rethrow_exception(hostError);\n";
            commonSource << "    }\n";
            commonSource << "    if (workerError) {\n";
            commonSource << "      std::rethrow_exception(workerError);\n";
            commonSource << "    }\n";
            if (repcutSkipEmptyUpdate)
            {
                commonSource << "    return anyPendingUpdate;\n";
            }
            commonSource << "  } catch (...) {\n";
            commonSource << "    active_phase_fns_ = nullptr;\n";
            commonSource << "    shutdown_phase_workers_();\n";
            commonSource << "    throw;\n";
            commonSource << "  }\n";
            commonSource << "}\n\n";
            if (fastTscTiming)
            {
                commonSource << "double " + simClass + "::get_tsc_to_ns_scale_() const noexcept {\n";
                commonSource << "#if defined(__x86_64__)\n";
                commonSource << "  if (cached_tsc_to_ns_ > 0.0) {\n";
                commonSource << "    return cached_tsc_to_ns_;\n";
                commonSource << "  }\n";
                commonSource << "  const auto steadyEnd = WolviClock::now();\n";
                commonSource << "  const std::uint64_t tickEnd = __builtin_ia32_rdtsc();\n";
                commonSource << "  const std::uint64_t steadyNs = elapsed_ns_(tsc_cal_steady_begin_, steadyEnd);\n";
                commonSource << "  const std::uint64_t ticks = tickEnd > tsc_cal_tick_begin_ ? (tickEnd - tsc_cal_tick_begin_) : 0;\n";
                commonSource << "  cached_tsc_to_ns_ = (ticks > 0 && steadyNs > 0)\n";
                commonSource << "      ? (static_cast<double>(steadyNs) / static_cast<double>(ticks))\n";
                commonSource << "      : 0.5;\n";
                commonSource << "  return cached_tsc_to_ns_;\n";
                commonSource << "#else\n";
                commonSource << "  return 1.0;\n";
                commonSource << "#endif\n";
                commonSource << "}\n\n";
            }
            commonSource << "" + simClass + "::PartTimingStats " + simClass + "::collect_part_timing_stats_(std::size_t partIndex) const {\n";
            commonSource << "  PartTimingStats total = part_timing_stats_[partIndex];\n";
            commonSource << "  for (const auto& workerStats : part_timing_worker_stats_) {\n";
            commonSource << "    total.input_apply_ns += workerStats[partIndex].input_apply_ns;\n";
            commonSource << "    total.eval_ns += workerStats[partIndex].eval_ns;\n";
            commonSource << "    total.update_push_ns += workerStats[partIndex].update_push_ns;\n";
            commonSource << "    total.total_ns += workerStats[partIndex].total_ns;\n";
            commonSource << "  }\n";
            if (fastTscTiming)
            {
                commonSource << "  const double scale = get_tsc_to_ns_scale_();\n";
                commonSource << "  total.input_apply_ns = scale_ticks_to_ns_(total.input_apply_ns, scale);\n";
                commonSource << "  total.eval_ns = scale_ticks_to_ns_(total.eval_ns, scale);\n";
                commonSource << "  total.update_push_ns = scale_ticks_to_ns_(total.update_push_ns, scale);\n";
                commonSource << "  total.total_ns = scale_ticks_to_ns_(total.total_ns, scale);\n";
            }
            commonSource << "  return total;\n";
            commonSource << "}\n\n";
            commonSource << "void " + simClass + "::report_step_timing_() const {\n";
            commonSource << "  if (step_timing_.steps == 0) {\n";
            commonSource << "    return;\n";
            commonSource << "  }\n";
            if (fastTscTiming)
            {
                commonSource << "  const double tickScale = get_tsc_to_ns_scale_();\n";
                commonSource << "  const std::uint64_t totalStepNs = scale_ticks_to_ns_(step_timing_.total_ns, tickScale);\n";
                commonSource << "  const std::uint64_t inputLoadNs = scale_ticks_to_ns_(step_timing_.input_load_ns, tickScale);\n";
                commonSource << "  const std::uint64_t partEvalNs = scale_ticks_to_ns_(step_timing_.part_eval_ns, tickScale);\n";
                commonSource << "  const std::uint64_t globalUpdateNs = scale_ticks_to_ns_(step_timing_.global_update_ns, tickScale);\n";
                commonSource << "  const double steps = static_cast<double>(step_timing_.steps);\n";
                commonSource << "  const double totalMs = static_cast<double>(totalStepNs) / 1.0e6;\n";
                commonSource << "  const auto printPhase = [&](const char* name, std::uint64_t ns) {\n";
                commonSource << "    const double totalPhaseMs = static_cast<double>(ns) / 1.0e6;\n";
                commonSource << "    const double avgPhaseUs = static_cast<double>(ns) / steps / 1.0e3;\n";
                commonSource << "    const double pct = totalStepNs == 0 ? 0.0 :\n";
                commonSource << "                       (100.0 * static_cast<double>(ns) / static_cast<double>(totalStepNs));\n";
                commonSource << "    std::fprintf(stderr,\n";
                commonSource << "                 \"[WOLVI][step-timing] %s total=%.3f ms avg=%.3f us pct=%.2f%%\\n\",\n";
                commonSource << "                 name,\n";
                commonSource << "                 totalPhaseMs,\n";
                commonSource << "                 avgPhaseUs,\n";
                commonSource << "                 pct);\n";
                commonSource << "  };\n";
                commonSource << "  std::fprintf(stderr,\n";
                commonSource << "               \"[WOLVI][step-timing] steps=%llu total=%.3f ms avg=%.3f us\\n\",\n";
                commonSource << "               static_cast<unsigned long long>(step_timing_.steps),\n";
                commonSource << "               totalMs,\n";
                commonSource << "               totalMs * 1000.0 / steps);\n";
                commonSource << "  printPhase(\"input_load\", inputLoadNs);\n";
                commonSource << "  printPhase(\"part_eval\", partEvalNs);\n";
                commonSource << "  printPhase(\"global_update\", globalUpdateNs);\n";
            }
            else
            {
                commonSource << "  const double steps = static_cast<double>(step_timing_.steps);\n";
                commonSource << "  const double totalMs = static_cast<double>(step_timing_.total_ns) / 1.0e6;\n";
                commonSource << "  const auto printPhase = [&](const char* name, std::uint64_t ns) {\n";
                commonSource << "    const double totalPhaseMs = static_cast<double>(ns) / 1.0e6;\n";
                commonSource << "    const double avgPhaseUs = static_cast<double>(ns) / steps / 1.0e3;\n";
                commonSource << "    const double pct = step_timing_.total_ns == 0 ? 0.0 :\n";
                commonSource << "                       (100.0 * static_cast<double>(ns) / static_cast<double>(step_timing_.total_ns));\n";
                commonSource << "    std::fprintf(stderr,\n";
                commonSource << "                 \"[WOLVI][step-timing] %s total=%.3f ms avg=%.3f us pct=%.2f%%\\n\",\n";
                commonSource << "                 name,\n";
                commonSource << "                 totalPhaseMs,\n";
                commonSource << "                 avgPhaseUs,\n";
                commonSource << "                 pct);\n";
                commonSource << "  };\n";
                commonSource << "  std::fprintf(stderr,\n";
                commonSource << "               \"[WOLVI][step-timing] steps=%llu total=%.3f ms avg=%.3f us\\n\",\n";
                commonSource << "               static_cast<unsigned long long>(step_timing_.steps),\n";
                commonSource << "               totalMs,\n";
                commonSource << "               totalMs * 1000.0 / steps);\n";
                commonSource << "  printPhase(\"input_load\", step_timing_.input_load_ns);\n";
                commonSource << "  printPhase(\"part_eval\", step_timing_.part_eval_ns);\n";
                commonSource << "  printPhase(\"global_update\", step_timing_.global_update_ns);\n";
            }
            commonSource << "}\n\n";
            commonSource << "void " + simClass + "::report_part_timing_() const {\n";
            commonSource << "  if (step_count_ == 0) {\n";
            commonSource << "    return;\n";
            commonSource << "  }\n";
            commonSource << "  static constexpr std::array<const char*, " << manifest.units.size() << "> kPartNames = {";
            for (std::size_t i = 0; i < manifest.units.size(); ++i)
            {
                if (i != 0)
                {
                    commonSource << ", ";
                }
                commonSource << "\"" << manifest.units[i].instanceName << "\"";
            }
            commonSource << "};\n";
            commonSource << "  for (std::size_t partIndex = 0; partIndex < kPartNames.size(); ++partIndex) {\n";
            commonSource << "    const PartTimingStats partStats = collect_part_timing_stats_(partIndex);\n";
            commonSource << "    const double totalMs = static_cast<double>(partStats.total_ns) / 1.0e6;\n";
            commonSource << "    const double avgUs = static_cast<double>(partStats.total_ns) /\n";
            commonSource << "                         static_cast<double>(step_count_) / 1.0e3;\n";
            commonSource << "    const double inputApplyAvgUs = static_cast<double>(partStats.input_apply_ns) /\n";
            commonSource << "                                   static_cast<double>(step_count_) / 1.0e3;\n";
            commonSource << "    const double evalAvgUs = static_cast<double>(partStats.eval_ns) /\n";
            commonSource << "                             static_cast<double>(step_count_) / 1.0e3;\n";
            commonSource << "    const double updatePushAvgUs = static_cast<double>(partStats.update_push_ns) /\n";
            commonSource << "                                   static_cast<double>(step_count_) / 1.0e3;\n";
            commonSource << "    std::fprintf(stderr,\n";
            commonSource << "                 \"[WOLVI][part-timing] part=%s steps=%llu total=%.3f ms avg=%.3f us input_apply=%.3f us eval=%.3f us update_push=%.3f us\\n\",\n";
            commonSource << "                 kPartNames[partIndex],\n";
            commonSource << "                 static_cast<unsigned long long>(step_count_),\n";
            commonSource << "                 totalMs,\n";
            commonSource << "                 avgUs,\n";
            commonSource << "                 inputApplyAvgUs,\n";
            commonSource << "                 evalAvgUs,\n";
            commonSource << "                 updatePushAvgUs);\n";
            commonSource << "  }\n";
            commonSource << "}\n\n";
            commonSource << "void " + simClass + "::dump_timing_jsonl_() const {\n";
            commonSource << "  const char* path = std::getenv(\"WOLVI_REPCUT_TIMING_JSONL\");\n";
            commonSource << "  if (path == nullptr || *path == '\\0') {\n";
            commonSource << "    return;\n";
            commonSource << "  }\n";
            commonSource << "  FILE* file = std::fopen(path, \"w\");\n";
            commonSource << "  if (file == nullptr) {\n";
            commonSource << "    return;\n";
            commonSource << "  }\n";
            commonSource << "  if (step_timing_.steps != 0) {\n";
            if (fastTscTiming)
            {
                commonSource << "    const double tickScale = get_tsc_to_ns_scale_();\n";
                commonSource << "    const std::uint64_t totalStepNs = scale_ticks_to_ns_(step_timing_.total_ns, tickScale);\n";
                commonSource << "    const std::uint64_t inputLoadNs = scale_ticks_to_ns_(step_timing_.input_load_ns, tickScale);\n";
                commonSource << "    const std::uint64_t partEvalNs = scale_ticks_to_ns_(step_timing_.part_eval_ns, tickScale);\n";
                commonSource << "    const std::uint64_t globalUpdateNs = scale_ticks_to_ns_(step_timing_.global_update_ns, tickScale);\n";
                commonSource << "    const double steps = static_cast<double>(step_timing_.steps);\n";
                commonSource << "    const double totalMs = static_cast<double>(totalStepNs) / 1.0e6;\n";
                commonSource << "    const double avgUs = static_cast<double>(totalStepNs) / steps / 1.0e3;\n";
                if (deferNegedgeActive)
                {
                    commonSource << "    std::fprintf(file,\n";
                    commonSource << "                 \"{\\\"record_type\\\":\\\"step_timing_summary\\\",\\\"schema_version\\\":1,\\\"steps\\\":%llu,\\\"barrier_dispatches\\\":%llu,\\\"fused_pairs\\\":%llu,\\\"total_ms\\\":%.3f,\\\"avg_us\\\":%.3f}\\n\",\n";
                    commonSource << "                 static_cast<unsigned long long>(step_timing_.steps),\n";
                    commonSource << "                 static_cast<unsigned long long>(step_timing_.barrier_dispatches),\n";
                    commonSource << "                 static_cast<unsigned long long>(step_timing_.fused_pairs),\n";
                    commonSource << "                 totalMs,\n";
                    commonSource << "                 avgUs);\n";
                }
                else
                {
                    commonSource << "    std::fprintf(file,\n";
                    commonSource << "                 \"{\\\"record_type\\\":\\\"step_timing_summary\\\",\\\"schema_version\\\":1,\\\"steps\\\":%llu,\\\"total_ms\\\":%.3f,\\\"avg_us\\\":%.3f}\\n\",\n";
                    commonSource << "                 static_cast<unsigned long long>(step_timing_.steps),\n";
                    commonSource << "                 totalMs,\n";
                    commonSource << "                 avgUs);\n";
                }
                commonSource << "    const auto dumpPhase = [&](const char* name, std::uint64_t ns) {\n";
                commonSource << "      const double phaseTotalMs = static_cast<double>(ns) / 1.0e6;\n";
                commonSource << "      const double phaseAvgUs = static_cast<double>(ns) / steps / 1.0e3;\n";
                commonSource << "      const double pct = totalStepNs == 0 ? 0.0 :\n";
                commonSource << "                         (100.0 * static_cast<double>(ns) / static_cast<double>(totalStepNs));\n";
                commonSource << "      std::fprintf(file,\n";
                commonSource << "                   \"{\\\"record_type\\\":\\\"step_timing_phase\\\",\\\"schema_version\\\":1,\\\"phase\\\":\\\"%s\\\",\\\"steps\\\":%llu,\\\"total_ms\\\":%.3f,\\\"avg_us\\\":%.3f,\\\"pct\\\":%.2f}\\n\",\n";
                commonSource << "                   name,\n";
                commonSource << "                   static_cast<unsigned long long>(step_timing_.steps),\n";
                commonSource << "                   phaseTotalMs,\n";
                commonSource << "                   phaseAvgUs,\n";
                commonSource << "                   pct);\n";
                commonSource << "    };\n";
                commonSource << "    dumpPhase(\"input_load\", inputLoadNs);\n";
                commonSource << "    dumpPhase(\"part_eval\", partEvalNs);\n";
                commonSource << "    dumpPhase(\"global_update\", globalUpdateNs);\n";
            }
            else
            {
                commonSource << "    const double steps = static_cast<double>(step_timing_.steps);\n";
                commonSource << "    const double totalMs = static_cast<double>(step_timing_.total_ns) / 1.0e6;\n";
                commonSource << "    const double avgUs = static_cast<double>(step_timing_.total_ns) / steps / 1.0e3;\n";
                if (deferNegedgeActive)
                {
                    commonSource << "    std::fprintf(file,\n";
                    commonSource << "                 \"{\\\"record_type\\\":\\\"step_timing_summary\\\",\\\"schema_version\\\":1,\\\"steps\\\":%llu,\\\"barrier_dispatches\\\":%llu,\\\"fused_pairs\\\":%llu,\\\"total_ms\\\":%.3f,\\\"avg_us\\\":%.3f}\\n\",\n";
                    commonSource << "                 static_cast<unsigned long long>(step_timing_.steps),\n";
                    commonSource << "                 static_cast<unsigned long long>(step_timing_.barrier_dispatches),\n";
                    commonSource << "                 static_cast<unsigned long long>(step_timing_.fused_pairs),\n";
                    commonSource << "                 totalMs,\n";
                    commonSource << "                 avgUs);\n";
                }
                else
                {
                    commonSource << "    std::fprintf(file,\n";
                    commonSource << "                 \"{\\\"record_type\\\":\\\"step_timing_summary\\\",\\\"schema_version\\\":1,\\\"steps\\\":%llu,\\\"total_ms\\\":%.3f,\\\"avg_us\\\":%.3f}\\n\",\n";
                    commonSource << "                 static_cast<unsigned long long>(step_timing_.steps),\n";
                    commonSource << "                 totalMs,\n";
                    commonSource << "                 avgUs);\n";
                }
                commonSource << "    const auto dumpPhase = [&](const char* name, std::uint64_t ns) {\n";
                commonSource << "      const double phaseTotalMs = static_cast<double>(ns) / 1.0e6;\n";
                commonSource << "      const double phaseAvgUs = static_cast<double>(ns) / steps / 1.0e3;\n";
                commonSource << "      const double pct = step_timing_.total_ns == 0 ? 0.0 :\n";
                commonSource << "                         (100.0 * static_cast<double>(ns) / static_cast<double>(step_timing_.total_ns));\n";
                commonSource << "      std::fprintf(file,\n";
                commonSource << "                   \"{\\\"record_type\\\":\\\"step_timing_phase\\\",\\\"schema_version\\\":1,\\\"phase\\\":\\\"%s\\\",\\\"steps\\\":%llu,\\\"total_ms\\\":%.3f,\\\"avg_us\\\":%.3f,\\\"pct\\\":%.2f}\\n\",\n";
                commonSource << "                   name,\n";
                commonSource << "                   static_cast<unsigned long long>(step_timing_.steps),\n";
                commonSource << "                   phaseTotalMs,\n";
                commonSource << "                   phaseAvgUs,\n";
                commonSource << "                   pct);\n";
                commonSource << "    };\n";
                commonSource << "    dumpPhase(\"input_load\", step_timing_.input_load_ns);\n";
                commonSource << "    dumpPhase(\"part_eval\", step_timing_.part_eval_ns);\n";
                commonSource << "    dumpPhase(\"global_update\", step_timing_.global_update_ns);\n";
            }
            commonSource << "  }\n";
            commonSource << "  if (step_count_ != 0) {\n";
            commonSource << "    static constexpr std::array<const char*, " << manifest.units.size() << "> kPartNames = {";
            for (std::size_t i = 0; i < manifest.units.size(); ++i)
            {
                if (i != 0)
                {
                    commonSource << ", ";
                }
                commonSource << "\"" << manifest.units[i].instanceName << "\"";
            }
            commonSource << "};\n";
            commonSource << "    for (std::size_t partIndex = 0; partIndex < kPartNames.size(); ++partIndex) {\n";
            commonSource << "      const PartTimingStats partStats = collect_part_timing_stats_(partIndex);\n";
            commonSource << "      const double totalMs = static_cast<double>(partStats.total_ns) / 1.0e6;\n";
            commonSource << "      const double avgUs = static_cast<double>(partStats.total_ns) /\n";
            commonSource << "                           static_cast<double>(step_count_) / 1.0e3;\n";
            commonSource << "      const double inputApplyTotalMs = static_cast<double>(partStats.input_apply_ns) / 1.0e6;\n";
            commonSource << "      const double inputApplyAvgUs = static_cast<double>(partStats.input_apply_ns) /\n";
            commonSource << "                                    static_cast<double>(step_count_) / 1.0e3;\n";
            commonSource << "      const double evalTotalMs = static_cast<double>(partStats.eval_ns) / 1.0e6;\n";
            commonSource << "      const double evalAvgUs = static_cast<double>(partStats.eval_ns) /\n";
            commonSource << "                               static_cast<double>(step_count_) / 1.0e3;\n";
            commonSource << "      const double updatePushTotalMs = static_cast<double>(partStats.update_push_ns) / 1.0e6;\n";
            commonSource << "      const double updatePushAvgUs = static_cast<double>(partStats.update_push_ns) /\n";
            commonSource << "                                   static_cast<double>(step_count_) / 1.0e3;\n";
            commonSource << "      std::fprintf(file,\n";
            commonSource << "                   \"{\\\"record_type\\\":\\\"part_timing\\\",\\\"schema_version\\\":1,\\\"part_name\\\":\\\"%s\\\",\\\"steps\\\":%llu,\\\"total_ms\\\":%.3f,\\\"avg_us\\\":%.3f,\\\"input_apply_total_ms\\\":%.3f,\\\"input_apply_avg_us\\\":%.3f,\\\"eval_total_ms\\\":%.3f,\\\"eval_avg_us\\\":%.3f,\\\"update_push_total_ms\\\":%.3f,\\\"update_push_avg_us\\\":%.3f}\\n\",\n";
            commonSource << "                   kPartNames[partIndex],\n";
            commonSource << "                   static_cast<unsigned long long>(step_count_),\n";
            commonSource << "                   totalMs,\n";
            commonSource << "                   avgUs,\n";
            commonSource << "                   inputApplyTotalMs,\n";
            commonSource << "                   inputApplyAvgUs,\n";
            commonSource << "                   evalTotalMs,\n";
            commonSource << "                   evalAvgUs,\n";
            commonSource << "                   updatePushTotalMs,\n";
            commonSource << "                   updatePushAvgUs);\n";
            commonSource << "    }\n";
            commonSource << "  }\n";
            commonSource << "  std::fclose(file);\n";
            commonSource << "}\n\n";
            if (repcutSkipEmptyUpdate)
            {
                if (hasEarlyTopOutputs)
                {
                    commonSource << "void " + simClass + "::refresh_early_top_outputs_() {\n"
                                 << earlyTopOutputsBody.str() << "}\n\n";
                }
                if (hasFinalTopOutputs)
                {
                    commonSource << "void " + simClass + "::refresh_final_top_outputs_() {\n"
                                 << finalTopOutputsBody.str() << "}\n\n";
                }
            }
            const auto guardWord = [&](const DeferNegedgeWordGuard &guard, bool useDriverPort) -> std::string
            {
                const std::string &instName = useDriverPort ? guard.driverInstanceName : guard.repInstanceName;
                const std::string &portName = useDriverPort ? guard.driverPortName : guard.repPortName;
                const auto &uInfo = unitInfoByInstance.at(instName);
                const std::string field = uInfo.memberName + "->" + uInfo.portCppMemberByName.at(portName);
                const auto &pDesc = uInfo.portDescByName.at(portName);
                const std::string wordExpr = pDesc.isWide
                    ? ("static_cast<std::uint64_t>(" + field + "[" + std::to_string(guard.wordIndex) + "u])")
                    : ("static_cast<std::uint64_t>(" + field + ")");
                return wordExpr;
            };

            const auto emitMarkEarlyUpdateDirty = [&](const char *indent)
            {
                if (!repcutInputSummary)
                {
                    return;
                }
                if (earlyUpdateTouchesEarly)
                {
                    commonSource << indent << "early_inputs_dirty_ = true;\n";
                }
                if (earlyUpdateTouchesNormal)
                {
                    commonSource << indent << "normal_inputs_dirty_ = true;\n";
                }
            };
            const auto emitMarkFinalUpdateDirty = [&](const char *indent)
            {
                if (!repcutInputSummary)
                {
                    return;
                }
                if (finalUpdateTouchesEarly)
                {
                    commonSource << indent << "early_inputs_dirty_ = true;\n";
                }
                if (finalUpdateTouchesNormal)
                {
                    commonSource << indent << "normal_inputs_dirty_ = true;\n";
                }
            };

            std::string pgoResetExpr = "false";
            std::string pgoFallbackClockExpr = "true";
            if (grhSim && emitPgoProbeHooks)
            {
                for (const auto &signal : topInputs)
                {
                    if (signal.desc.isWide) continue;
                    if (signal.originalName == "reset" || signal.originalName == "rst")
                    {
                        pgoResetExpr = signal.memberName + " != 0";
                        break;
                    }
                    if (signal.originalName == "reset_n" || signal.originalName == "rst_n")
                    {
                        pgoResetExpr = signal.memberName + " == 0";
                    }
                }
                if (!deferNegedgePlan.clockTopPort.empty())
                {
                    if (const auto clkIt = topInputByPort.find(deferNegedgePlan.clockTopPort);
                        clkIt != topInputByPort.end() && !clkIt->second.desc.isWide)
                    {
                        pgoFallbackClockExpr = clkIt->second.memberName + " != 0";
                    }
                }
                else
                {
                    for (const auto &signal : topInputs)
                    {
                        if (signal.desc.isWide) continue;
                        if (signal.originalName == "clock" || signal.originalName == "clk")
                        {
                            pgoFallbackClockExpr = signal.memberName + " != 0";
                            break;
                        }
                    }
                }
            }
            const auto emitPgoStepEntryHook = [&](std::string_view clockExpr)
            {
                if (!grhSim || !emitPgoProbeHooks) return;
                commonSource << "#ifdef WOLVRIX_PGO_PROBE\n";
                commonSource << "  if (grhsim_pgo_probe::on_step_entry(" << pgoResetExpr << ", " << clockExpr << ")) {\n";
                commonSource << "    step_timing_ = {};\n";
                commonSource << "    for (auto& s : part_timing_stats_) s = {};\n";
                commonSource << "    for (auto& ws : part_timing_worker_stats_) ws = {};\n";
                if (fastTscTiming)
                {
                    commonSource << "    cached_tsc_to_ns_ = 0.0;\n";
                }
                commonSource << "  }\n";
                commonSource << "#endif\n";
            };

            if (deferNegedgeActive)
            {
                const std::string clockMember = topInputByPort.at(deferNegedgePlan.clockTopPort).memberName;
                commonSource << "bool " + simClass + "::can_defer_negedge_step_() const noexcept {\n";
                commonSource << "  if (!phase_parallel_ || executed_steps_ < 2 || !prev_step_clock_ || " << clockMember << ") {\n";
                commonSource << "    return false;\n";
                commonSource << "  }\n";
                if (!negEdgeDescs.empty())
                {
                    commonSource << "  if (phase_worker_count_ != normal_eval_step_fns_.size() ||\n";
                    commonSource << "      !phase_host_spin_infinite_ || !phase_worker_spin_infinite_) {\n";
                    commonSource << "    return false;\n";
                    commonSource << "  }\n";
                }
                for (const auto &signal : topInputs)
                {
                    if (signal.originalName == deferNegedgePlan.clockTopPort)
                    {
                        continue;
                    }
                    commonSource << "  if (" << signal.memberName << " != last_pos_" << signal.memberName << ") {\n";
                    commonSource << "    return false;\n";
                    commonSource << "  }\n";
                }
                if (receiverPullActive && (!deferNegedgePlan.portGuards.empty() || !deferNegedgePlan.wordGuards.empty()))
                {
                    struct Checks
                    {
                        bool whole = false;
                        std::vector<const DeferNegedgeWordGuard *> words;
                    };
                    std::map<std::string, std::map<std::string, Checks>> checks;
                    for (const auto &g : deferNegedgePlan.portGuards)
                        checks[g.driverInstanceName][g.driverPortName].whole = true;
                    for (const auto &g : deferNegedgePlan.wordGuards)
                        checks[g.driverInstanceName][g.driverPortName].words.push_back(&g);
                    commonSource << "  if (pending_pull_bank_ >= 0) {\n"
                                 << "    const auto bank = static_cast<std::size_t>(pending_pull_bank_);\n";
                    for (const auto &[unit, ports] : checks)
                    {
                        const std::size_t pubIdx = publisherIndexByInstance.at(unit);
                        const auto &pub = publisherUnits[pubIdx];
                        if (bitmaskBoundaryActive)
                        {
                            const std::size_t pubOutWords =
                                std::max<std::size_t>(1u, (pub.trackedOutputCount + 63u) / 64u);
                            std::vector<std::uint64_t> wholeMasks(pubOutWords, UINT64_C(0));
                            std::vector<std::pair<std::size_t, const Checks *>> wordChecks;
                            for (const auto &[port, check] : ports)
                            {
                                const std::size_t outIdx = unitInfoByInstance.at(unit).outputIndexByName.at(port);
                                if (check.whole)
                                {
                                    wholeMasks[outIdx / 64u] |= (UINT64_C(1) << (outIdx % 64u));
                                }
                                else
                                {
                                    wordChecks.emplace_back(outIdx, &check);
                                }
                            }
                            commonSource << "    if ((pending_published_sender_mask_[" << (pubIdx / 64u)
                                         << "u] & UINT64_C(" << (UINT64_C(1) << (pubIdx % 64u))
                                         << ")) != UINT64_C(0)) {\n";
                            for (std::size_t ow = 0; ow < pubOutWords; ++ow)
                            {
                                if (wholeMasks[ow] != UINT64_C(0))
                                {
                                    commonSource << "      if ((" << pub.bankMemberName << "[bank].output_change_words["
                                                 << ow << "u] & UINT64_C(" << wholeMasks[ow]
                                                 << ")) != UINT64_C(0)) return false;\n";
                                }
                            }
                            for (const auto &[outIdx, checkPtr] : wordChecks)
                            {
                                commonSource << "      if ((" << pub.bankMemberName << "[bank].output_change_words["
                                             << (outIdx / 64u) << "u] & UINT64_C("
                                             << (UINT64_C(1) << (outIdx % 64u)) << ")) != UINT64_C(0)) {\n";
                                for (const auto *g : checkPtr->words)
                                {
                                    const auto driver = guardWord(*g, true);
                                    const auto receiver = guardWord(*g, false);
                                    if (g->mask == UINT64_MAX)
                                        commonSource << "        if (" << driver << " != " << receiver << ") return false;\n";
                                    else
                                        commonSource << "        if (((" << driver << " ^ " << receiver << ") & UINT64_C("
                                                     << g->mask << ")) != 0) return false;\n";
                                }
                                commonSource << "      }\n";
                            }
                            commonSource << "    }\n";
                        }
                        else
                        {
                            commonSource << "    if (" << pub.bankMemberName << "[bank].any_changed) {\n";
                            for (const auto &[port, check] : ports)
                            {
                                commonSource << "      if (" << pub.bankMemberName << "[bank].output_changes["
                                             << unitInfoByInstance.at(unit).outputIndexByName.at(port) << "u]) {\n";
                                if (check.whole) commonSource << "        return false;\n";
                                else for (const auto *g : check.words)
                                {
                                    const auto driver = guardWord(*g, true);
                                    const auto receiver = guardWord(*g, false);
                                    if (g->mask == UINT64_MAX)
                                        commonSource << "        if (" << driver << " != " << receiver << ") return false;\n";
                                    else
                                        commonSource << "        if (((" << driver << " ^ " << receiver << ") & UINT64_C("
                                                     << g->mask << ")) != 0) return false;\n";
                                }
                                commonSource << "      }\n";
                            }
                            commonSource << "    }\n";
                        }
                    }
                    commonSource << "  }\n";
                }
                else if (!receiverPullActive)
                {
                    for (const auto &pg : deferNegedgePlan.portGuards)
                    {
                        const auto &info = unitInfoByInstance.at(pg.instanceName);
                        commonSource << "  if (" << info.memberName << "->input_changes_["
                                     << info.inputIndexByName.at(pg.portName) * inputChangeStride << "u]) return false;\n";
                    }
                    for (std::size_t i = 0; i < deferNegedgePlan.wordGuards.size(); ++i)
                    {
                        const auto &g = deferNegedgePlan.wordGuards[i];
                        commonSource << "  if ((" << guardWord(g, false) << " & UINT64_C(" << g.mask
                                     << ")) != last_pos_slice_guards_[" << i << "u]) return false;\n";
                    }
                }
                commonSource << "  return true;\n";
                commonSource << "}\n\n";

                commonSource << "bool " + simClass + "::can_fuse_deferred_with_current_() const noexcept {\n";
                commonSource << "  if (!" << clockMember << ") {\n";
                commonSource << "    return false;\n";
                commonSource << "  }\n";
                if (!negEdgeDescs.empty())
                {
                    commonSource << "  return phase_parallel_ &&\n";
                    commonSource << "         phase_worker_count_ == normal_eval_step_fns_.size() &&\n";
                    commonSource << "         phase_host_spin_infinite_ &&\n";
                    commonSource << "         phase_worker_spin_infinite_;\n";
                }
                else
                {
                    commonSource << "  return true;\n";
                }
                commonSource << "}\n\n";

                commonSource << "void " + simClass + "::snapshot_pos_defer_baseline_() noexcept {\n";
                for (const auto &signal : topInputs)
                {
                    if (signal.originalName == deferNegedgePlan.clockTopPort)
                    {
                        continue;
                    }
                    commonSource << "  last_pos_" << signal.memberName << " = " << signal.memberName << ";\n";
                }
                for (std::size_t g = 0; !receiverPullActive && g < deferNegedgePlan.wordGuards.size(); ++g)
                {
                    commonSource << "  last_pos_slice_guards_[" << g << "u] = "
                                 << guardWord(deferNegedgePlan.wordGuards[g], false) << " & UINT64_C(" << deferNegedgePlan.wordGuards[g].mask << ");\n";
                }
                commonSource << "}\n\n";

                commonSource << "void " + simClass + "::run_single_step_() {\n";
                if (fastTscTiming)
                {
                    commonSource << "  cached_tsc_to_ns_ = 0.0;\n";
                }
                commonSource << "  ++step_count_;\n";
                commonSource << "  ++step_timing_.steps;\n";
                commonSource << "  ++step_timing_.barrier_dispatches;\n";
                emitPgoStepEntryHook(clockMember + " != 0");
                commonSource << "  const auto stepBegin = " << clockNowExpr() << ";\n";
                if (receiverPullActive)
                {
                    commonSource << "  active_pull_bank_ = pending_pull_bank_;\n";
                    if (bitmaskBoundaryActive)
                    {
                        commonSource << "  active_pull_sender_mask_ = pending_published_sender_mask_;\n";
                        commonSource << "  active_pull_has_first_eval_ = pending_published_first_eval_;\n";
                    }
                    commonSource << "  active_write_bank_ = (active_pull_bank_ == 0) ? 1u : 0u;\n";
                }
                commonSource << "  bool anyFinalUpdate = run_phase_workers_(normal_eval_step_fns_);\n";
                if (receiverPullActive)
                {
                    commonSource << "  active_pull_bank_ = -1;\n";
                }
                commonSource << "  normal_inputs_dirty_ = false;\n";
                commonSource << "  if (" << clockMember << ") {\n";
                commonSource << "    snapshot_pos_defer_baseline_();\n";
                commonSource << "  }\n";
                if (receiverPullActive)
                {
                    commonSource << "  pending_pull_bank_ = anyFinalUpdate ? static_cast<int>(active_write_bank_) : -1;\n";
                    if (bitmaskBoundaryActive)
                    {
                        commonSource << "  if (anyFinalUpdate) {\n"
                                     << "    pending_published_sender_mask_ = last_phase_published_sender_mask_;\n"
                                     << "    pending_published_first_eval_ = last_phase_published_first_eval_;\n"
                                     << "  } else {\n"
                                     << "    pending_published_sender_mask_.fill(UINT64_C(0));\n"
                                     << "    pending_published_first_eval_ = false;\n"
                                     << "  }\n";
                    }
                }
                const auto normalEvalEnd = "normalEvalEnd";
                commonSource << "  const auto " << normalEvalEnd << " = " << clockNowExpr() << ";\n";
                commonSource << "  step_timing_.part_eval_ns += " << clockElapsedExpr("stepBegin", normalEvalEnd) << ";\n";
                if (!receiverPullActive)
                {
                    commonSource << "  if (anyFinalUpdate) {\n";
                    commonSource << "    (void)run_phase_workers_(normal_update_step_fns_);\n";
                    emitMarkFinalUpdateDirty("    ");
                    commonSource << "  }\n";
                }
                if (hasFinalTopOutputs)
                {
                    commonSource << "  refresh_final_top_outputs_();\n";
                }
                commonSource << "  ++executed_steps_;\n";
                commonSource << "  prev_step_clock_ = " << clockMember << ";\n";
                commonSource << "  const auto finalUpdateEnd = " << clockNowExpr() << ";\n";
                commonSource << "  step_timing_.global_update_ns += " << clockElapsedExpr("normalEvalEnd", "finalUpdateEnd") << ";\n";
                commonSource << "  step_timing_.total_ns += " << clockElapsedExpr("stepBegin", "finalUpdateEnd") << ";\n";
                commonSource << "}\n\n";

                commonSource << "void " + simClass + "::flush_deferred_negedge_() {\n";
                commonSource << "  if (!deferred_negedge_pending_) {\n";
                commonSource << "    return;\n";
                commonSource << "  }\n";
                for (const auto &signal : topInputs)
                {
                    commonSource << "  const auto saved_" << signal.memberName << " = " << signal.memberName << ";\n";
                    commonSource << "  " << signal.memberName << " = deferred_" << signal.memberName << ";\n";
                }
                commonSource << "  normal_inputs_dirty_ = deferred_normal_inputs_dirty_;\n";
                commonSource << "  deferred_normal_inputs_dirty_ = false;\n";
                commonSource << "  deferred_negedge_pending_ = false;\n";
                commonSource << "  try {\n";
                commonSource << "    run_single_step_();\n";
                for (const auto &signal : topInputs)
                {
                    commonSource << "    " << signal.memberName << " = saved_" << signal.memberName << ";\n";
                }
                commonSource << "  } catch (...) {\n";
                for (const auto &signal : topInputs)
                {
                    commonSource << "    " << signal.memberName << " = saved_" << signal.memberName << ";\n";
                }
                commonSource << "    throw;\n";
                commonSource << "  }\n";
                commonSource << "}\n\n";

                commonSource << "void " + simClass + "::run_fused_negedge_posedge_step_() {\n";
                if (fastTscTiming)
                {
                    commonSource << "  cached_tsc_to_ns_ = 0.0;\n";
                }
                commonSource << "  step_count_ += 2;\n";
                commonSource << "  step_timing_.steps += 2;\n";
                commonSource << "  ++step_timing_.barrier_dispatches;\n";
                commonSource << "  ++step_timing_.fused_pairs;\n";
                commonSource << "  deferred_negedge_pending_ = false;\n";
                if (!negEdgeDescs.empty())
                {
                    commonSource << "  ++fused_sync_epoch_;\n";
                }
                emitPgoStepEntryHook("true");
                commonSource << "  const auto stepBegin = " << clockNowExpr() << ";\n";
                if (receiverPullActive)
                {
                    commonSource << "  active_pull_bank_ = pending_pull_bank_;\n";
                    if (bitmaskBoundaryActive)
                    {
                        commonSource << "  active_pull_sender_mask_ = pending_published_sender_mask_;\n";
                        commonSource << "  active_pull_has_first_eval_ = pending_published_first_eval_;\n";
                    }
                    commonSource << "  active_write_bank_ = (active_pull_bank_ == 0) ? 1u : 0u;\n";
                }
                commonSource << "  bool anyFinalUpdate = run_phase_workers_(fused_eval_step_fns_);\n";
                if (receiverPullActive)
                {
                    commonSource << "  active_pull_bank_ = -1;\n";
                }
                commonSource << "  deferred_normal_inputs_dirty_ = false;\n";
                commonSource << "  normal_inputs_dirty_ = false;\n";
                commonSource << "  snapshot_pos_defer_baseline_();\n";
                if (receiverPullActive)
                {
                    commonSource << "  pending_pull_bank_ = anyFinalUpdate ? static_cast<int>(active_write_bank_) : -1;\n";
                    if (bitmaskBoundaryActive)
                    {
                        commonSource << "  if (anyFinalUpdate) {\n"
                                     << "    pending_published_sender_mask_ = last_phase_published_sender_mask_;\n"
                                     << "    pending_published_first_eval_ = last_phase_published_first_eval_;\n"
                                     << "  } else {\n"
                                     << "    pending_published_sender_mask_.fill(UINT64_C(0));\n"
                                     << "    pending_published_first_eval_ = false;\n"
                                     << "  }\n";
                    }
                }
                commonSource << "  const auto normalEvalEnd = " << clockNowExpr() << ";\n";
                commonSource << "  step_timing_.part_eval_ns += " << clockElapsedExpr("stepBegin", "normalEvalEnd") << ";\n";
                if (!receiverPullActive)
                {
                    commonSource << "  if (anyFinalUpdate) {\n";
                    commonSource << "    (void)run_phase_workers_(normal_update_step_fns_);\n";
                    emitMarkFinalUpdateDirty("    ");
                    commonSource << "  }\n";
                }
                if (hasFinalTopOutputs)
                {
                    commonSource << "  refresh_final_top_outputs_();\n";
                }
                commonSource << "  executed_steps_ += 2;\n";
                commonSource << "  prev_step_clock_ = true;\n";
                commonSource << "  const auto finalUpdateEnd = " << clockNowExpr() << ";\n";
                commonSource << "  step_timing_.global_update_ns += " << clockElapsedExpr("normalEvalEnd", "finalUpdateEnd") << ";\n";
                commonSource << "  step_timing_.total_ns += " << clockElapsedExpr("stepBegin", "finalUpdateEnd") << ";\n";
                commonSource << "}\n\n";
            }

            commonSource << "void " + simClass + "::step() {\n";
            if (deferNegedgeActive)
            {
                commonSource << "  if (deferred_negedge_pending_) {\n";
                commonSource << "    if (can_fuse_deferred_with_current_()) {\n";
                commonSource << "      run_fused_negedge_posedge_step_();\n";
                commonSource << "      return;\n";
                commonSource << "    }\n";
                commonSource << "    flush_deferred_negedge_();\n";
                commonSource << "  }\n";
                commonSource << "  if (can_defer_negedge_step_()) {\n";
                for (const auto &signal : topInputs)
                {
                    commonSource << "    deferred_" << signal.memberName << " = " << signal.memberName << ";\n";
                }
                commonSource << "    deferred_normal_inputs_dirty_ = normal_inputs_dirty_;\n";
                commonSource << "    normal_inputs_dirty_ = false;\n";
                commonSource << "    deferred_negedge_pending_ = true;\n";
                commonSource << "    prev_step_clock_ = false;\n";
                commonSource << "    return;\n";
                commonSource << "  }\n";
                commonSource << "  run_single_step_();\n";
                commonSource << "}\n";
            }
            else
            {
                if (fastTscTiming)
                {
                    commonSource << "  cached_tsc_to_ns_ = 0.0;\n";
                }
                commonSource << "  ++step_count_;\n";
                commonSource << "  ++step_timing_.steps;\n";
                commonSource << "  ++step_timing_.barrier_dispatches;\n";
                emitPgoStepEntryHook(pgoFallbackClockExpr);
                commonSource << "  const auto stepBegin = " << clockNowExpr() << ";\n";
                if (repcutFuseLoadEpoch)
                {
                    commonSource << "  auto phaseCursor = stepBegin;\n";
                    if (earlyEvalMethodCount != 0)
                    {
                        commonSource << "  (void)run_phase_workers_(early_eval_step_fns_);\n";
                        if (repcutInputSummary)
                        {
                            commonSource << "  early_inputs_dirty_ = false;\n";
                        }
                        const auto earlyEvalEnd = "earlyEvalEnd";
                        commonSource << "  const auto " << earlyEvalEnd << " = " << clockNowExpr() << ";\n";
                        commonSource << "  step_timing_.part_eval_ns += " << clockElapsedExpr("phaseCursor", earlyEvalEnd) << ";\n";
                        commonSource << "  phaseCursor = " << earlyEvalEnd << ";\n";
                    }
                    if (earlyUpdateMethodCount != 0 || (repcutSkipEmptyUpdate && hasEarlyTopOutputs))
                    {
                        if (earlyUpdateMethodCount != 0)
                        {
                            if (repcutSkipEmptyUpdate && !hasAnyUntrackedEarlyUpdates)
                            {
                                commonSource << "  bool anyEarlyUpdate = false;\n";
                                for (const auto &earlyMember : earlyUnitsWithEarlyUpdates)
                                {
                                    commonSource << "  anyEarlyUpdate = anyEarlyUpdate || " << earlyMember << "->any_output_changed();\n";
                                }
                                commonSource << "  if (anyEarlyUpdate) {\n";
                                commonSource << "    (void)run_phase_workers_(early_update_step_fns_);\n";
                                emitMarkEarlyUpdateDirty("    ");
                                commonSource << "  }\n";
                            }
                            else
                            {
                                commonSource << "  " << (repcutSkipEmptyUpdate ? "(void)" : "")
                                             << "run_phase_workers_(early_update_step_fns_);\n";
                                emitMarkEarlyUpdateDirty("  ");
                            }
                        }
                        if (repcutSkipEmptyUpdate && hasEarlyTopOutputs)
                        {
                            commonSource << "  refresh_early_top_outputs_();\n";
                        }
                        const std::string earlyEndName = "earlyUpdateEnd";
                        commonSource << "  const auto " << earlyEndName << " = " << clockNowExpr() << ";\n";
                        commonSource << "  step_timing_.global_update_ns += " << clockElapsedExpr("phaseCursor", earlyEndName) << ";\n";
                        commonSource << "  phaseCursor = " << earlyEndName << ";\n";
                    }
                    if (receiverPullActive)
                    {
                        commonSource << "  active_pull_bank_ = pending_pull_bank_;\n";
                        if (bitmaskBoundaryActive)
                        {
                            commonSource << "  active_pull_sender_mask_ = pending_published_sender_mask_;\n";
                            commonSource << "  active_pull_has_first_eval_ = pending_published_first_eval_;\n";
                        }
                        commonSource << "  active_write_bank_ = (active_pull_bank_ == 0) ? 1u : 0u;\n";
                    }
                    if (repcutSkipEmptyUpdate)
                    {
                        commonSource << "  bool anyFinalUpdate = run_phase_workers_(normal_eval_step_fns_);\n";
                    }
                    else
                    {
                        commonSource << "  run_phase_workers_(normal_eval_step_fns_);\n";
                    }
                    if (receiverPullActive)
                    {
                        commonSource << "  active_pull_bank_ = -1;\n";
                        commonSource << "  pending_pull_bank_ = anyFinalUpdate ? static_cast<int>(active_write_bank_) : -1;\n";
                        if (bitmaskBoundaryActive)
                        {
                            commonSource << "  if (anyFinalUpdate) {\n"
                                         << "    pending_published_sender_mask_ = last_phase_published_sender_mask_;\n"
                                         << "    pending_published_first_eval_ = last_phase_published_first_eval_;\n"
                                         << "  } else {\n"
                                         << "    pending_published_sender_mask_.fill(UINT64_C(0));\n"
                                         << "    pending_published_first_eval_ = false;\n"
                                         << "  }\n";
                        }
                    }
                    if (repcutInputSummary)
                    {
                        commonSource << "  normal_inputs_dirty_ = false;\n";
                    }
                    commonSource << "  const auto normalEvalEnd = " << clockNowExpr() << ";\n";
                    commonSource << "  step_timing_.part_eval_ns += " << clockElapsedExpr("phaseCursor", "normalEvalEnd") << ";\n";
                    if (receiverPullActive)
                    {
                        if (hasFinalTopOutputs)
                        {
                            commonSource << "  refresh_final_top_outputs_();\n";
                        }
                    }
                    else if (repcutSkipEmptyUpdate && !hasAnyUntrackedFinalUpdates)
                    {
                        for (const auto &earlyMember : earlyUnitsWithFinalUpdates)
                        {
                            commonSource << "  anyFinalUpdate = anyFinalUpdate || " << earlyMember << "->any_output_changed();\n";
                        }
                        commonSource << "  if (anyFinalUpdate) {\n";
                        commonSource << "    (void)run_phase_workers_(normal_update_step_fns_);\n";
                        emitMarkFinalUpdateDirty("    ");
                        commonSource << "  }\n";
                        if (hasFinalTopOutputs)
                        {
                            commonSource << "  refresh_final_top_outputs_();\n";
                        }
                    }
                    else
                    {
                        commonSource << "  " << (repcutSkipEmptyUpdate ? "(void)" : "")
                                     << "run_phase_workers_(normal_update_step_fns_);\n";
                        if (normalUpdateMethodCount != 0)
                        {
                            emitMarkFinalUpdateDirty("  ");
                        }
                        if (repcutSkipEmptyUpdate && hasFinalTopOutputs)
                        {
                            commonSource << "  refresh_final_top_outputs_();\n";
                        }
                    }
                    commonSource << "  const auto finalUpdateEnd = " << clockNowExpr() << ";\n";
                    commonSource << "  step_timing_.global_update_ns += " << clockElapsedExpr("normalEvalEnd", "finalUpdateEnd") << ";\n";
                    commonSource << "  step_timing_.total_ns += " << clockElapsedExpr("stepBegin", "finalUpdateEnd") << ";\n";
                }
                else
                {
                    commonSource << "  const auto inputLoadBegin = stepBegin;\n";
                    if (grhSim)
                    {
                        commonSource << "  " << (repcutSkipEmptyUpdate ? "(void)" : "")
                                     << "run_phase_workers_(load_step_fns_);\n";
                    }
                    else
                    {
                        commonSource << "  run_host_phase_(load_step_fns_);\n";
                    }
                    commonSource << "  const auto inputLoadEnd = " << clockNowExpr() << ";\n";
                    commonSource << "  step_timing_.input_load_ns += " << clockElapsedExpr("inputLoadBegin", "inputLoadEnd") << ";\n";
                    const auto earlyEvalBegin = "earlyEvalBegin";
                    commonSource << "  const auto " << earlyEvalBegin << " = inputLoadEnd;\n";
                    commonSource << "  " << (repcutSkipEmptyUpdate ? "(void)" : "")
                                 << "run_phase_workers_(early_eval_step_fns_);\n";
                    if (repcutInputSummary && earlyEvalMethodCount != 0)
                    {
                        commonSource << "  early_inputs_dirty_ = false;\n";
                    }
                    commonSource << "  const auto earlyEvalEnd = " << clockNowExpr() << ";\n";
                    commonSource << "  step_timing_.part_eval_ns += " << clockElapsedExpr(earlyEvalBegin, "earlyEvalEnd") << ";\n";
                    commonSource << "  const auto earlyUpdateBegin = earlyEvalEnd;\n";
                    if (repcutSkipEmptyUpdate && !hasAnyUntrackedEarlyUpdates)
                    {
                        if (earlyUpdateMethodCount != 0)
                        {
                            commonSource << "  bool anyEarlyUpdate = false;\n";
                            for (const auto &earlyMember : earlyUnitsWithEarlyUpdates)
                            {
                                commonSource << "  anyEarlyUpdate = anyEarlyUpdate || " << earlyMember << "->any_output_changed();\n";
                            }
                            commonSource << "  if (anyEarlyUpdate) {\n";
                            commonSource << "    (void)run_phase_workers_(early_update_step_fns_);\n";
                            emitMarkEarlyUpdateDirty("    ");
                            commonSource << "  }\n";
                        }
                    }
                    else
                    {
                        commonSource << "  " << (repcutSkipEmptyUpdate ? "(void)" : "")
                                     << "run_phase_workers_(early_update_step_fns_);\n";
                        if (earlyUpdateMethodCount != 0)
                        {
                            emitMarkEarlyUpdateDirty("  ");
                        }
                    }
                    if (repcutSkipEmptyUpdate && hasEarlyTopOutputs)
                    {
                        commonSource << "  refresh_early_top_outputs_();\n";
                    }
                    commonSource << "  const auto earlyUpdateEnd = " << clockNowExpr() << ";\n";
                    commonSource << "  step_timing_.global_update_ns += " << clockElapsedExpr("earlyUpdateBegin", "earlyUpdateEnd") << ";\n";
                    commonSource << "  const auto normalEvalBegin = earlyUpdateEnd;\n";
                    if (repcutSkipEmptyUpdate)
                    {
                        commonSource << "  bool anyFinalUpdate = run_phase_workers_(normal_eval_step_fns_);\n";
                    }
                    else
                    {
                        commonSource << "  run_phase_workers_(normal_eval_step_fns_);\n";
                    }
                    if (repcutInputSummary)
                    {
                        commonSource << "  normal_inputs_dirty_ = false;\n";
                    }
                    commonSource << "  const auto normalEvalEnd = " << clockNowExpr() << ";\n";
                    commonSource << "  step_timing_.part_eval_ns += " << clockElapsedExpr("normalEvalBegin", "normalEvalEnd") << ";\n";
                    commonSource << "  const auto finalUpdateBegin = normalEvalEnd;\n";
                    if (repcutSkipEmptyUpdate && !hasAnyUntrackedFinalUpdates)
                    {
                        for (const auto &earlyMember : earlyUnitsWithFinalUpdates)
                        {
                            commonSource << "  anyFinalUpdate = anyFinalUpdate || " << earlyMember << "->any_output_changed();\n";
                        }
                        commonSource << "  if (anyFinalUpdate) {\n";
                        commonSource << "    (void)run_phase_workers_(normal_update_step_fns_);\n";
                        emitMarkFinalUpdateDirty("    ");
                        commonSource << "  }\n";
                    }
                    else
                    {
                        commonSource << "  " << (repcutSkipEmptyUpdate ? "(void)" : "")
                                     << "run_phase_workers_(normal_update_step_fns_);\n";
                        if (normalUpdateMethodCount != 0)
                        {
                            emitMarkFinalUpdateDirty("  ");
                        }
                    }
                    if (repcutSkipEmptyUpdate && hasFinalTopOutputs)
                    {
                        commonSource << "  refresh_final_top_outputs_();\n";
                    }
                    commonSource << "  const auto finalUpdateEnd = " << clockNowExpr() << ";\n";
                    commonSource << "  step_timing_.global_update_ns += " << clockElapsedExpr("finalUpdateBegin", "finalUpdateEnd") << ";\n";
                    commonSource << "  step_timing_.total_ns += " << clockElapsedExpr("stepBegin", "finalUpdateEnd") << ";\n";
                }
                commonSource << "}\n";
            }
            sources.push_back(WrapperCode::SourceFile{
                "" + simStem + "_common.cpp",
                commonSource.str(),
            });

            for (std::size_t chunkIndex = 0; chunkIndex < loadChunks.size(); ++chunkIndex)
            {
                std::unordered_set<std::string> seenChunkModels;
                std::vector<std::string> chunkModels;
                std::ostringstream chunkSource;
                for (const std::size_t methodIndex : loadChunks[chunkIndex])
                {
                    const auto &method = loadMethods[methodIndex];
                    for (const auto &modelType : method.modelTypes)
                    {
                        if (seenChunkModels.insert(modelType).second)
                        {
                            chunkModels.push_back(modelType);
                        }
                    }
                }
                emitSourcePreamble(chunkSource, chunkModels);
                for (const std::size_t methodIndex : loadChunks[chunkIndex])
                {
                    chunkSource << loadMethods[methodIndex].definition << "\n";
                }
                sources.push_back(WrapperCode::SourceFile{
                    "" + simStem + "_load_" + std::to_string(chunkIndex) + ".cpp",
                    chunkSource.str(),
                });
            }

            for (std::size_t chunkIndex = 0; chunkIndex < evalChunks.size(); ++chunkIndex)
            {
                std::unordered_set<std::string> seenChunkModels;
                std::vector<std::string> chunkModels;
                std::ostringstream chunkSource;
                for (const std::size_t methodIndex : evalChunks[chunkIndex])
                {
                    const auto &method = evalMethods[methodIndex];
                    for (const auto &modelType : method.modelTypes)
                    {
                        if (seenChunkModels.insert(modelType).second)
                        {
                            chunkModels.push_back(modelType);
                        }
                    }
                }
                emitSourcePreamble(chunkSource, chunkModels);
                for (const std::size_t methodIndex : evalChunks[chunkIndex])
                {
                    chunkSource << evalMethods[methodIndex].definition << "\n";
                }
                sources.push_back(WrapperCode::SourceFile{
                    "" + simStem + "_eval_" + std::to_string(chunkIndex) + ".cpp",
                    chunkSource.str(),
                });
            }

            for (std::size_t chunkIndex = 0; chunkIndex < fusedEvalChunks.size(); ++chunkIndex)
            {
                std::unordered_set<std::string> seenChunkModels;
                std::vector<std::string> chunkModels;
                std::ostringstream chunkSource;
                for (const std::size_t methodIndex : fusedEvalChunks[chunkIndex])
                {
                    const auto &method = fusedEvalMethods[methodIndex];
                    for (const auto &modelType : method.modelTypes)
                    {
                        if (seenChunkModels.insert(modelType).second)
                        {
                            chunkModels.push_back(modelType);
                        }
                    }
                }
                emitSourcePreamble(chunkSource, chunkModels);
                for (const std::size_t methodIndex : fusedEvalChunks[chunkIndex])
                {
                    chunkSource << fusedEvalMethods[methodIndex].definition << "\n";
                }
                sources.push_back(WrapperCode::SourceFile{
                    "" + simStem + "_fused_eval_" + std::to_string(chunkIndex) + ".cpp",
                    chunkSource.str(),
                });
            }

            for (std::size_t chunkIndex = 0; chunkIndex < updateChunks.size(); ++chunkIndex)
            {
                std::unordered_set<std::string> seenChunkModels;
                std::vector<std::string> chunkModels;
                std::ostringstream chunkSource;
                for (const std::size_t methodIndex : updateChunks[chunkIndex])
                {
                    const auto &method = updateMethods[methodIndex];
                    for (const auto &modelType : method.modelTypes)
                    {
                        if (seenChunkModels.insert(modelType).second)
                        {
                            chunkModels.push_back(modelType);
                        }
                    }
                }
                emitSourcePreamble(chunkSource, chunkModels);
                for (const std::size_t methodIndex : updateChunks[chunkIndex])
                {
                    chunkSource << updateMethods[methodIndex].definition << "\n";
                }
                sources.push_back(WrapperCode::SourceFile{
                    "" + simStem + "_update_" + std::to_string(chunkIndex) + ".cpp",
                    chunkSource.str(),
                });
            }

            return WrapperCode{header.str(), std::move(sources)};
        }

        BuildGlueCode generateBuildGlueCode(const PackageManifest &manifest,
                                            const std::vector<std::string> &wrapperSourceNames)
        {
            std::unordered_set<std::string> usedUnitKeys;
            struct UnitBuildInfo
            {
                std::string key;
                std::string instanceName;
                std::string moduleName;
                std::string prefix;
                std::string fileList;
                std::string mdirExpr;
            };
            std::vector<UnitBuildInfo> units;
            units.reserve(manifest.units.size());
            for (const auto &unit : manifest.units)
            {
                const std::string key = makeUniqueIdentifier(unit.instanceName, usedUnitKeys);
                units.push_back(UnitBuildInfo{
                    key,
                    unit.instanceName,
                    unit.moduleName,
                    "V" + unit.moduleName,
                    (std::filesystem::path("verilate") / (unit.instanceName + ".f")).generic_string(),
                    "$(VERILATED_DIR)/" + sanitizeIdentifier(unit.instanceName),
                });
            }

            std::ostringstream smokeMain;
            smokeMain << "#include \"wolvi_repcut_verilator_sim.h\"\n\n";
            smokeMain << "int main() {\n";
            smokeMain << "  WolviRepCutVerilatorSim sim;\n";
            smokeMain << "  for (unsigned step = 0; step < 200; ++step) {\n";
            smokeMain << "    sim.step();\n";
            smokeMain << "  }\n";
            smokeMain << "  return 0;\n";
            smokeMain << "}\n";

            std::ostringstream unitsMk;
            unitsMk << "PARTITIONED_UNITS :=";
            for (const auto &unit : units)
            {
                unitsMk << " " << unit.key;
            }
            unitsMk << "\n\n";
            unitsMk << "PARTITIONED_VERILATOR_FLAGS ?=\n";
            unitsMk << "PARTITIONED_UNIT_MAKE_J ?= $(if $(strip $(VM_BUILD_JOBS)),-j $(VM_BUILD_JOBS),)\n";
            unitsMk << "PARTITIONED_VM_PARALLEL_BUILDS ?= $(VM_PARALLEL_BUILDS)\n\n";
            unitsMk << "UNIT_MKS :=\n";
            unitsMk << "UNIT_ARCHIVES :=\n\n";
            for (const auto &unit : units)
            {
                unitsMk << "UNIT_" << unit.key << "_INSTANCE := " << unit.instanceName << "\n";
                unitsMk << "UNIT_" << unit.key << "_MODULE := " << unit.moduleName << "\n";
                unitsMk << "UNIT_" << unit.key << "_PREFIX := " << unit.prefix << "\n";
                unitsMk << "UNIT_" << unit.key << "_FILELIST := $(PACKAGE_ROOT)/" << unit.fileList << "\n";
                unitsMk << "UNIT_" << unit.key << "_MDIR := " << unit.mdirExpr << "\n";
                unitsMk << "UNIT_" << unit.key << "_MK := $(UNIT_" << unit.key << "_MDIR)/" << unit.prefix << ".mk\n";
                unitsMk << "UNIT_" << unit.key << "_ARCHIVE := $(UNIT_" << unit.key << "_MDIR)/" << unit.prefix << "__ALL.a\n";
                unitsMk << "UNIT_MKS += $(UNIT_" << unit.key << "_MK)\n";
                unitsMk << "UNIT_ARCHIVES += $(UNIT_" << unit.key << "_ARCHIVE)\n\n";

                unitsMk << "$(UNIT_" << unit.key << "_MK): $(UNIT_" << unit.key << "_FILELIST) $(SV_SOURCES)\n";
                unitsMk << "\t@mkdir -p $(@D)\n";
                unitsMk << "\t$(VERILATOR) --cc -f $(UNIT_" << unit.key << "_FILELIST) \\\n";
                unitsMk << "\t  $(PARTITIONED_VERILATOR_FLAGS) \\\n";
                unitsMk << "\t  --top-module $(UNIT_" << unit.key << "_MODULE) \\\n";
                unitsMk << "\t  --prefix $(UNIT_" << unit.key << "_PREFIX) \\\n";
                unitsMk << "\t  --Mdir $(UNIT_" << unit.key << "_MDIR)\n\n";

                unitsMk << "$(UNIT_" << unit.key << "_ARCHIVE): $(UNIT_" << unit.key << "_MK)\n";
                unitsMk << "\t$(MAKE) $(PARTITIONED_UNIT_MAKE_J) -C $(UNIT_" << unit.key
                        << "_MDIR) VM_PARALLEL_BUILDS=$(PARTITIONED_VM_PARALLEL_BUILDS) OBJCACHE= -f "
                        << unit.prefix << ".mk " << unit.prefix << "__ALL.a\n\n";
            }

            std::ostringstream makefile;
            makefile << "PACKAGE_ROOT ?= $(abspath .)\n";
            makefile << "VERILATOR ?= verilator\n";
            makefile << "VERILATOR_ROOT ?= $(shell $(VERILATOR) --getenv VERILATOR_ROOT 2>/dev/null)\n";
            makefile << "PARTITIONED_VERILATOR_FLAGS ?= --no-timing -Wno-STMTDLY -Wno-WIDTH -Wno-WIDTHTRUNC --output-split 30000 --output-split-cfuncs 30000\n";
            makefile << "BUILD_DIR ?= $(PACKAGE_ROOT)/build\n";
            makefile << "VERILATED_DIR ?= $(BUILD_DIR)/verilated\n";
            makefile << "VM_BUILD_JOBS ?=\n";
            makefile << "VM_PARALLEL_BUILDS ?= 1\n";
            makefile << "CXX ?= c++\n";
            makefile << "CXXFLAGS ?= -O2 -std=c++17\n";
            makefile << "CPPFLAGS ?=\n";
            makefile << "LDFLAGS ?=\n";
            makefile << "LDLIBS ?=\n";
            makefile << "SV_SOURCES := $(wildcard $(PACKAGE_ROOT)/sv/*.sv)\n";
            makefile << "WRAPPER_SRC_NAMES :=";
            for (const auto &sourceName : wrapperSourceNames)
            {
                makefile << " " << sourceName;
            }
            makefile << "\n";
            makefile << "WRAPPER_SRCS := $(addprefix $(PACKAGE_ROOT)/,$(WRAPPER_SRC_NAMES))\n";
            makefile << "WRAPPER_OBJS := $(addprefix $(BUILD_DIR)/,$(WRAPPER_SRC_NAMES:.cpp=.o))\n";
            makefile << "SMOKE_MAIN_OBJ := $(BUILD_DIR)/partitioned_smoke_main.o\n";
            makefile << "VERILATED_OBJ := $(BUILD_DIR)/verilated.o\n";
            makefile << "VERILATED_DPI_OBJ := $(BUILD_DIR)/verilated_dpi.o\n";
            makefile << "VERILATED_THREADS_OBJ := $(BUILD_DIR)/verilated_threads.o\n";
            makefile << "TARGET := $(BUILD_DIR)/partitioned-smoke\n";
            makefile << ".DEFAULT_GOAL := all\n";
            makefile << "\ninclude units.mk\n\n";
            makefile << "UNIT_INCLUDE_FLAGS := $(foreach unit,$(PARTITIONED_UNITS),-I$(UNIT_$(unit)_MDIR))\n";
            makefile << "COMMON_CPPFLAGS := -I$(PACKAGE_ROOT) -I$(VERILATOR_ROOT)/include -I$(VERILATOR_ROOT)/include/vltstd $(UNIT_INCLUDE_FLAGS) $(CPPFLAGS)\n";
            makefile << "\nall: $(TARGET)\n\n";
            makefile << "verilate-units: $(UNIT_ARCHIVES)\n\n";
            makefile << "$(BUILD_DIR):\n";
            makefile << "\t@mkdir -p $@\n\n";
            makefile << "$(VERILATED_OBJ): $(VERILATOR_ROOT)/include/verilated.cpp | $(BUILD_DIR)\n";
            makefile << "\t$(CXX) $(COMMON_CPPFLAGS) $(CXXFLAGS) -c -o $@ $<\n\n";
            makefile << "$(VERILATED_DPI_OBJ): $(VERILATOR_ROOT)/include/verilated_dpi.cpp | $(BUILD_DIR)\n";
            makefile << "\t$(CXX) $(COMMON_CPPFLAGS) $(CXXFLAGS) -c -o $@ $<\n\n";
            makefile << "$(VERILATED_THREADS_OBJ): $(VERILATOR_ROOT)/include/verilated_threads.cpp | $(BUILD_DIR)\n";
            makefile << "\t$(CXX) $(COMMON_CPPFLAGS) $(CXXFLAGS) -c -o $@ $<\n\n";
            makefile << "$(BUILD_DIR)/%.o: $(PACKAGE_ROOT)/%.cpp $(PACKAGE_ROOT)/wolvi_repcut_verilator_sim.h $(UNIT_ARCHIVES) | $(BUILD_DIR)\n";
            makefile << "\t$(CXX) $(COMMON_CPPFLAGS) $(CXXFLAGS) -c -o $@ $<\n\n";
            makefile << "$(SMOKE_MAIN_OBJ): $(PACKAGE_ROOT)/partitioned_smoke_main.cpp $(PACKAGE_ROOT)/wolvi_repcut_verilator_sim.h $(UNIT_ARCHIVES) | $(BUILD_DIR)\n";
            makefile << "\t$(CXX) $(COMMON_CPPFLAGS) $(CXXFLAGS) -c -o $@ $<\n\n";
            makefile << "$(TARGET): $(VERILATED_OBJ) $(VERILATED_DPI_OBJ) $(VERILATED_THREADS_OBJ) $(WRAPPER_OBJS) $(SMOKE_MAIN_OBJ) $(UNIT_ARCHIVES)\n";
            makefile << "\t$(CXX) $(LDFLAGS) -o $@ $(VERILATED_OBJ) $(VERILATED_DPI_OBJ) $(VERILATED_THREADS_OBJ) $(WRAPPER_OBJS) $(SMOKE_MAIN_OBJ) $(UNIT_ARCHIVES) $(LDLIBS) -ldl -pthread\n\n";
            makefile << "run: $(TARGET)\n";
            makefile << "\t$(TARGET)\n\n";
            makefile << "clean:\n";
            makefile << "\trm -rf $(BUILD_DIR)\n\n";
            makefile << ".PHONY: all verilate-units run clean\n";

            return BuildGlueCode{smokeMain.str(), unitsMk.str(), makefile.str()};
        }

        // A facade with the native GrhSIM public-port API lets existing clients
        // consume the package without including any partition's runtime header.
        std::string generateGrhSimFacade(const PackageManifest &manifest)
        {
            std::ostringstream out;
            out << "#pragma once\n#include \"wolvi_repcut_grhsim_sim.h\"\n\n";
            out << "#if defined(WOLVRIX_GRHSIM_PERF) && WOLVRIX_GRHSIM_PERF\n";
            out << "#error GrhSIM RepCut does not support per-model perf counters\n#endif\n";
            out << "#ifndef WOLVRIX_GRHSIM_PERF\n#define WOLVRIX_GRHSIM_PERF 0\n#endif\n\n";
            out << "class GrhSIM_" << manifest.topModule << " final {\n";
            out << "  WolviRepCutGrhSimSim model_;\npublic:\n";
            for (const auto &port : manifest.topInputs)
                out << "  " << cppSignalDesc(port.width, true).typeName << " "
                    << sanitizeIdentifier(port.name) << "{};\n";
            for (const auto &port : manifest.topOutputs)
                out << "  " << cppSignalDesc(port.width, true).typeName << " "
                    << sanitizeIdentifier(port.name) << "{};\n";
            out << "  void init() {\n    model_.init();\n";
            for (const auto &port : manifest.topInputs)
                out << "    " << sanitizeIdentifier(port.name) << " = {};\n";
            for (const auto &port : manifest.topOutputs)
                out << "    " << sanitizeIdentifier(port.name) << " = {};\n";
            out << "  }\n";
            out << "  void eval() {\n";
            for (const auto &port : manifest.topInputs)
                out << "    model_.set_" << sanitizeIdentifier(port.name) << "("
                    << sanitizeIdentifier(port.name) << ");\n";
            out << "    model_.step();\n";
            for (const auto &port : manifest.topOutputs)
                out << "    " << sanitizeIdentifier(port.name) << " = model_.get_"
                    << sanitizeIdentifier(port.name) << "();\n";
            out << "  }\n";
            out << "  void flush_deferred_step() {\n";
            out << "    model_.flush_deferred_step();\n";
            for (const auto &port : manifest.topOutputs)
                out << "    " << sanitizeIdentifier(port.name) << " = model_.get_"
                    << sanitizeIdentifier(port.name) << "();\n";
            out << "  }\n";
            out << "  void atClone() {\n";
            out << "    model_.at_clone();\n";
            for (const auto &port : manifest.topOutputs)
                out << "    " << sanitizeIdentifier(port.name) << " = model_.get_"
                    << sanitizeIdentifier(port.name) << "();\n";
            out << "  }\n";
            out << "  void set_runtime_profile_enabled(bool enabled) { model_.set_runtime_profile_enabled(enabled); }\n";
            out << "  void dump_runtime_profile() const { model_.dump_runtime_profile(); }\n";
            out << "};\n";
            return out.str();
        }

        std::string generateGrhSimMakefile(const PackageManifest &manifest,
                                           const std::vector<std::string> &sources)
        {
            std::ostringstream out;
            out << "CXX ?= c++\nAR ?= ar\nARFLAGS = rcs\n";
            out << "CXXFLAGS ?= -std=c++20 -O3\nCPPFLAGS ?=\n";
            emitGrhSimCompilerCompatibilityMakefile(out);
            out << "LIB := libgrhsim_" << manifest.topModule << ".a\nSRCS :=";
            for (const auto &source : sources) out << " " << source;
            out << "\nOBJS := $(SRCS:.cpp=.o)\nDEPS := $(OBJS:.o=.d)\n";
            out << ".DEFAULT_GOAL := all\n.DELETE_ON_ERROR:\n\nall: $(LIB)\n\n";
            out << "$(LIB): $(OBJS) Makefile\n";
            out << "\t$(RM) $@\n\t$(AR) $(ARFLAGS) $@ $(OBJS)\n\n";
            out << "%.o: %.cpp Makefile\n";
            out << "\t$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(GRHSIM_COMPILER_FLAGS) -I. -pthread -MMD -MP -c $< -o $@\n\n";
            out << "clean:\n\t$(RM) $(OBJS) $(DEPS) $(LIB)\n\n";
            out << "-include $(DEPS)\n.PHONY: all clean\n";
            return out.str();
        }

    } // namespace

    EmitResult EmitVerilatorRepCutPackage::emitImpl(const wolvrix::lib::grh::Design &design,
                                                    std::span<const wolvrix::lib::grh::Graph *const> topGraphs,
                                                    const EmitOptions &options)
    {
        return emitPackage(design, topGraphs, options, false);
    }

    EmitResult EmitVerilatorRepCutPackage::emitPackage(const wolvrix::lib::grh::Design &design,
                                                      std::span<const wolvrix::lib::grh::Graph *const> topGraphs,
                                                      const EmitOptions &options, bool grhSim)
    {
        EmitResult result;
        if (topGraphs.size() != 1 || topGraphs.front() == nullptr)
        {
            reportError(grhSim ? "emitGrhSimRepCutPackage expects exactly one top graph"
                               : "emitVerilatorRepCutPackage expects exactly one top graph");
            result.success = false;
            return result;
        }

        const wolvrix::lib::grh::Graph &topGraph = *topGraphs.front();
        const std::filesystem::path packageDir = resolveOutputDir(options);
        const std::filesystem::path svDir = packageDir / "sv";

        if (grhSim)
        {
            if (!topGraph.inoutPorts().empty())
            {
                reportError("GrhSIM RepCut does not support top-level inout ports", topGraph.symbol());
                result.success = false;
                return result;
            }
            for (const auto &[attribute, value] : options.attributes)
            {
                if (attribute == "cold_assert_dpi_imports" || attribute == "pgo_profile_path")
                {
                    continue;
                }
                if ((attribute != "proved_zero_value_elision" && attribute != "input_dirty_tracking" &&
                     attribute != "output_dirty_tracking" && attribute != "accumulate_bank" &&
                     attribute != "repcut_fuse_load_epoch" && attribute != "repcut_skip_empty_update" &&
                     attribute != "sparse_batch_dispatch" && attribute != "repcut_input_summary" &&
                     attribute != "mux1h_table_read" && attribute != "repcut_defer_negedge" &&
                     attribute != "repcut_single_eval_fused" && attribute != "repcut_tsc_timing" &&
                     attribute != "repcut_receiver_pull" && attribute != "repcut_bitmask_boundary" &&
                     attribute != "tzcnt_compute_dispatch" && attribute != "pgo_cold_split" &&
                     attribute != "repcut_retain_broadcast" && attribute != "repcut_dedup_logic" &&
                     attribute != "repcut_activity_pack" &&
                     attribute != "repcut_propagate_copies" && attribute != "repcut_producer_order" &&
                     attribute != "compact_input_changes" && attribute != "emit_pgo_probe_hooks") ||
                    (value != "0" && value != "1"))
                {
                    reportError("GrhSIM RepCut accepts only proved_zero_value_elision, input_dirty_tracking, output_dirty_tracking, "
                                "accumulate_bank, repcut_fuse_load_epoch, repcut_skip_empty_update, sparse_batch_dispatch, "
                                "repcut_input_summary, mux1h_table_read, repcut_defer_negedge, repcut_single_eval_fused, "
                                "repcut_tsc_timing, repcut_receiver_pull, repcut_bitmask_boundary, tzcnt_compute_dispatch, "
                                "pgo_cold_split, repcut_propagate_copies, repcut_producer_order, repcut_retain_broadcast, "
                                "repcut_dedup_logic, repcut_activity_pack, compact_input_changes and "
                                "emit_pgo_probe_hooks emitter attributes with values 0 or 1; "
                                "waveform and per-model perf are disabled");
                    result.success = false;
                    return result;
                }
            }
            std::unordered_set<std::string> facadeNames = {
                "model_", "init", "eval", "set_runtime_profile_enabled", "dump_runtime_profile",
                "WOLVRIX_GRHSIM_PERF", "WOLVI_REPCUT_GRHSIM_SIM_H", "WolviRepCutGrhSimSim",
                "GrhSIM_" + sanitizeIdentifier(topGraph.symbol())};
            const auto validPort = [&](const auto &port) {
                const std::string name = sanitizeIdentifier(port.name);
                if (isCppKeyword(name) || !facadeNames.insert(name).second)
                {
                    reportError("GrhSIM RepCut top port has a reserved or colliding C++ name", port.name);
                    return false;
                }
                if (topGraph.valueType(port.value) != wolvrix::lib::grh::ValueType::Logic ||
                    topGraph.valueWidth(port.value) <= 0)
                {
                    reportError("GrhSIM RepCut top ports must be fixed-width logic values", port.name);
                    return false;
                }
                return true;
            };
            for (const auto &port : topGraph.inputPorts())
                if (!validPort(port)) { result.success = false; return result; }
            for (const auto &port : topGraph.outputPorts())
                if (!validPort(port)) { result.success = false; return result; }

            // GrhSIM currently owns its file-handle table inside each model.
            // Passing the numeric handle across a partition boundary would
            // silently resolve it in a different table. Fixed standard output
            // descriptors need no table; reject operations that do until a
            // shared package runtime exists;
            // do this before emitting any unit or wrapper artifacts.
            static const std::unordered_set<std::string_view> fileHandleOperations = {
                "fopen", "ferror", "fdisplay", "fwrite", "fflush", "fclose"};
            for (const auto *reachableGraph : reachableGraphsFromTops(design, topGraphs))
            {
                for (const auto opId : reachableGraph->operations())
                {
                    const auto kind = reachableGraph->opKind(opId);
                    if (kind != wolvrix::lib::grh::OperationKind::kSystemFunction &&
                        kind != wolvrix::lib::grh::OperationKind::kSystemTask)
                    {
                        continue;
                    }
                    const auto name = getAttribute<std::string>(reachableGraph->getOperation(opId), "name");
                    if (name && fileHandleOperations.contains(*name))
                    {
                        // Operand 0 is callCond; operand 1 is the descriptor.
                        // Only direct, known standard streams need no table.
                        const auto operands = reachableGraph->opOperands(opId);
                        if ((*name == "fwrite" || *name == "fdisplay") && operands.size() >= 2 &&
                            reachableGraph->valueType(operands[1]) == wolvrix::lib::grh::ValueType::Logic &&
                            reachableGraph->valueWidth(operands[1]) == 32)
                        {
                            const auto def = reachableGraph->valueDef(operands[1]);
                            if (def.valid() && reachableGraph->opKind(def) == wolvrix::lib::grh::OperationKind::kConstant)
                            {
                                const auto literal = getAttribute<std::string>(
                                    reachableGraph->getOperation(def), "constValue");
                                if (literal)
                                {
                                    try
                                    {
                                        const auto descriptor = slang::SVInt::fromString(*literal).resize(32);
                                        if (!descriptor.hasUnknown())
                                        {
                                            const auto raw = descriptor.getRawPtr()[0];
                                            if (raw == UINT64_C(1) || raw == UINT64_C(0x80000001) ||
                                                raw == UINT64_C(0x80000002)) continue;
                                        }
                                    }
                                    catch (const std::exception &) {}
                                }
                            }
                        }
                        reportError("GrhSIM RepCut does not support $" + *name +
                                        ": file handles are model-local and no shared package file-handle context exists",
                                    reachableGraph->symbol() + "." + opSymbolRequired(*reachableGraph, opId));
                        result.success = false;
                        return result;
                    }
                }
            }
        }

        EmitSystemVerilog svEmitter(diagnostics());
        EmitOptions svOptions = options;
        svOptions.outputDir = svDir.string();
        svOptions.outputFilename = std::nullopt;
        svOptions.splitModules = true;
        svOptions.topOverrides.clear();
        svOptions.topOverrides.push_back(topGraph.symbol());

        const EmitResult svResult = grhSim ? EmitResult{} : svEmitter.emit(design, svOptions);
        if (!svResult.success)
        {
            result.success = false;
            return result;
        }
        result.artifacts = svResult.artifacts;

        const std::vector<const wolvrix::lib::grh::Graph *> emittedGraphs =
            reachableGraphsFromTops(design, topGraphs);
        if (!grhSim && emittedGraphs.size() != svResult.artifacts.size())
        {
            reportError("SV split emit artifacts do not match reachable graph count", topGraph.symbol());
            result.success = false;
            return result;
        }

        std::unordered_map<std::string, std::string> emittedModuleNameByGraph;
        emittedModuleNameByGraph.reserve(emittedGraphs.size());
        for (std::size_t i = 0; i < emittedGraphs.size(); ++i)
        {
            const auto *graph = emittedGraphs[i];
            if (!graph)
            {
                continue;
            }
            const std::string moduleName = grhSim ? sanitizeIdentifier(graph->symbol())
                : std::filesystem::path(svResult.artifacts[i]).stem().string();
            emittedModuleNameByGraph.emplace(graph->symbol(), moduleName);
        }

        PackageManifest manifest;
        auto topModuleIt = emittedModuleNameByGraph.find(topGraph.symbol());
        manifest.topModule = topModuleIt != emittedModuleNameByGraph.end() ? topModuleIt->second : topGraph.symbol();

        manifest.topInputs.reserve(topGraph.inputPorts().size());
        for (const auto &port : topGraph.inputPorts())
        {
            manifest.topInputs.push_back(ManifestPort{
                port.name,
                "input",
                topGraph.valueWidth(port.value),
                topGraph.valueSigned(port.value),
            });
        }
        manifest.topOutputs.reserve(topGraph.outputPorts().size());
        for (const auto &port : topGraph.outputPorts())
        {
            manifest.topOutputs.push_back(ManifestPort{
                port.name,
                "output",
                topGraph.valueWidth(port.value),
                topGraph.valueSigned(port.value),
            });
        }

        std::unordered_map<wolvrix::lib::grh::ValueId, DriverDesc, wolvrix::lib::grh::ValueIdHash> drivers;
        std::unordered_map<EdgeKey, std::size_t, EdgeKeyHash> edgeIndex;
        drivers.reserve(topGraph.values().size());

        for (const auto &port : topGraph.inputPorts())
        {
            drivers.emplace(port.value, DriverDesc{DriverDesc::Kind::Top, {}, port.name, {}});
        }
        if (grhSim)
        {
            // RepCut preserves undriven RTL nets in its wrapper. Native
            // two-state GrhSIM initializes their logic storage to zero;
            // preserve that behavior across the package input boundary.
            for (const auto value : topGraph.values())
            {
                if (!topGraph.valueDef(value).valid() && drivers.find(value) == drivers.end() &&
                    topGraph.valueType(value) == wolvrix::lib::grh::ValueType::Logic &&
                    topGraph.valueWidth(value) > 0)
                {
                    drivers.emplace(value, DriverDesc{DriverDesc::Kind::Const, {}, {},
                        std::to_string(topGraph.valueWidth(value)) + "'h0"});
                }
            }
        }
        for (const auto opId : topGraph.operations())
        {
            if (topGraph.opKind(opId) != wolvrix::lib::grh::OperationKind::kConstant)
            {
                continue;
            }
            const auto results = topGraph.opResults(opId);
            if (results.empty())
            {
                continue;
            }
            const auto constValue = getAttribute<std::string>(topGraph.getOperation(opId), "constValue");
            if (!constValue)
            {
                reportError("Constant driver is missing constValue attribute", opSymbolRequired(topGraph, opId));
                result.success = false;
                return result;
            }
            drivers.emplace(results.front(), DriverDesc{DriverDesc::Kind::Const, {}, {}, *constValue});
        }

        auto appendSink = [&](std::string kind,
                              wolvrix::lib::grh::ValueId signalValue,
                              const DriverDesc &driver,
                              SinkDesc sink)
        {
            const EdgeKey key{std::move(kind), signalValue};
            auto it = edgeIndex.find(key);
            if (it == edgeIndex.end())
            {
                ManifestEdge edge;
                edge.signal = valueSymbolRequired(topGraph, signalValue);
                edge.width = topGraph.valueWidth(signalValue);
                edge.isSigned = topGraph.valueSigned(signalValue);
                edge.kind = key.kind;
                edge.driver = driver;
                edge.sinks.push_back(std::move(sink));
                edgeIndex.emplace(key, manifest.connections.size());
                manifest.connections.push_back(std::move(edge));
                return;
            }
            manifest.connections[it->second].sinks.push_back(std::move(sink));
        };

        std::unordered_set<std::string> seenInstances;
        seenInstances.reserve(topGraph.operations().size());
        std::unordered_set<std::string> usedWrapperModuleNames;
        std::unordered_map<std::string, UnitShimInfo> unitShimByInstance;
        unitShimByInstance.reserve(topGraph.operations().size());
        std::unordered_map<const wolvrix::lib::grh::Graph *, OutputProvenanceMemo> provenanceMemoByGraph;

        std::vector<PendingUnitInputs> pendingUnitInputs;
        std::vector<AliasAssign> aliasAssigns;
        aliasAssigns.reserve(topGraph.operations().size());

        for (const auto opId : topGraph.operations())
        {
            const auto kind = topGraph.opKind(opId);
            if (kind == wolvrix::lib::grh::OperationKind::kAssign)
            {
                const auto operands = topGraph.opOperands(opId);
                const auto results = topGraph.opResults(opId);
                if (operands.size() == 1 && results.size() == 1)
                {
                    aliasAssigns.push_back(AliasAssign{operands.front(), results.front()});
                }
                continue;
            }
            if (kind != wolvrix::lib::grh::OperationKind::kInstance &&
                kind != wolvrix::lib::grh::OperationKind::kBlackbox)
            {
                continue;
            }

            const auto op = topGraph.getOperation(opId);
            const auto moduleGraphName = getAttribute<std::string>(op, "moduleName");
            const auto inputNames = getAttribute<std::vector<std::string>>(op, "inputPortName");
            const auto outputNames = getAttribute<std::vector<std::string>>(op, "outputPortName");
            const auto inoutNames = getAttribute<std::vector<std::string>>(op, "inoutPortName").value_or(std::vector<std::string>{});
            if (!moduleGraphName || !inputNames || !outputNames)
            {
                reportError("Instance is missing moduleName or port-name attributes", opSymbolRequired(topGraph, opId));
                result.success = false;
                return result;
            }
            if (!inoutNames.empty())
            {
                reportError("emitVerilatorRepCutPackage does not support top-level unit inout ports yet",
                            opSymbolRequired(topGraph, opId));
                result.success = false;
                return result;
            }

            const auto *unitGraph = design.findGraph(*moduleGraphName);
            if (!unitGraph)
            {
                reportError("Instance module graph not found", *moduleGraphName);
                result.success = false;
                return result;
            }

            const std::string instanceName =
                getAttribute<std::string>(op, "instanceName").value_or(opSymbolRequired(topGraph, opId));
            if (!seenInstances.insert(instanceName).second)
            {
                reportError("Duplicate top-level unit instance name", instanceName);
                result.success = false;
                return result;
            }

            auto emittedNameIt = emittedModuleNameByGraph.find(unitGraph->symbol());
            const std::string emittedModuleName =
                emittedNameIt != emittedModuleNameByGraph.end() ? emittedNameIt->second : unitGraph->symbol();
            const std::string wrapperModuleName =
                makeUniqueIdentifier("WolviRepCutUnit_" + instanceName, usedWrapperModuleNames);
            const std::filesystem::path emittedSvPath = svDir / (emittedModuleName + ".sv");

            UnitShimInfo shim;
            try
            {
                if (grhSim)
                {
                    shim.wrapperModuleName = wrapperModuleName;
                    for (const auto &port : unitGraph->inputPorts())
                    {
                        const auto member = "in_" + std::to_string(shim.inputPortByGraphName.size());
                        shim.inputPortByGraphName.emplace(port.name, member);
                        shim.wrapperPorts.push_back({member, "input", unitGraph->valueWidth(port.value),
                                                     unitGraph->valueSigned(port.value)});
                    }
                    for (const auto &port : unitGraph->outputPorts())
                    {
                        const auto member = "out_" + std::to_string(shim.outputPortByGraphName.size());
                        shim.outputPortByGraphName.emplace(port.name, member);
                        shim.wrapperPorts.push_back({member, "output", unitGraph->valueWidth(port.value),
                                                     unitGraph->valueSigned(port.value)});
                    }
                }
                else shim = buildUnitShim(*unitGraph, emittedModuleName, emittedSvPath, wrapperModuleName);
            }
            catch (const std::exception &ex)
            {
                reportError(ex.what(), instanceName);
                result.success = false;
                return result;
            }

            if (!grhSim)
            {
            const std::filesystem::path shimSvPath = packageDir / shim.wrapperSourceSv;
            auto shimSvStream = openOutputFile(shimSvPath);
            if (!shimSvStream)
            {
                result.success = false;
                return result;
            }
            *shimSvStream << shim.wrapperSvText;
            result.artifacts.push_back(shimSvPath.string());
            }
            unitShimByInstance.emplace(instanceName, shim);
            const auto &storedShim = unitShimByInstance.at(instanceName);

            manifest.serialEvalOrder.push_back(instanceName);
            manifest.units.push_back(ManifestUnit{
                instanceName,
                unitGraph->symbol(),
                storedShim.wrapperModuleName,
                storedShim.wrapperSourceSv,
                storedShim.wrapperPorts,
                ManifestUnit::Phase::Normal,
            });

            const auto operands = topGraph.opOperands(opId);
            const auto results = topGraph.opResults(opId);
            if (operands.size() < inputNames->size() || results.size() < outputNames->size())
            {
                reportError("Instance port counts do not match operands/results", instanceName);
                result.success = false;
                return result;
            }

            for (std::size_t i = 0; i < outputNames->size(); ++i)
            {
                const auto graphOutput = unitGraph->outputPortValue((*outputNames)[i]);
                if (!graphOutput.valid())
                {
                    reportError("Failed to find instance output in unit graph",
                                instanceName + "." + (*outputNames)[i]);
                    result.success = false;
                    return result;
                }
                auto &provenanceMemo = provenanceMemoByGraph[unitGraph];
                const OutputProvenance provenance = outputProvenance(*unitGraph, graphOutput, provenanceMemo);
                const auto mappedOutputIt = storedShim.outputPortByGraphName.find((*outputNames)[i]);
                if (mappedOutputIt == storedShim.outputPortByGraphName.end())
                {
                    reportError("Failed to map instance output port to generated shim port",
                                instanceName + "." + (*outputNames)[i]);
                    result.success = false;
                    return result;
                }
                drivers[results[i]] = DriverDesc{
                    DriverDesc::Kind::Unit,
                    instanceName,
                    mappedOutputIt->second,
                    {},
                    provenance.effect,
                    provenance.state,
                };
            }

            std::vector<std::string> mappedInputNames;
            mappedInputNames.reserve(inputNames->size());
            for (const auto &inputName : *inputNames)
            {
                const auto mappedInputIt = storedShim.inputPortByGraphName.find(inputName);
                if (mappedInputIt == storedShim.inputPortByGraphName.end())
                {
                    reportError("Failed to map instance input port to generated shim port",
                                instanceName + "." + inputName);
                    result.success = false;
                    return result;
                }
                mappedInputNames.push_back(mappedInputIt->second);
            }
            pendingUnitInputs.push_back(PendingUnitInputs{
                instanceName,
                std::move(mappedInputNames),
                std::vector<wolvrix::lib::grh::ValueId>(operands.begin(), operands.begin() + inputNames->size()),
            });
        }

        bool changed = true;
        while (changed)
        {
            changed = false;
            for (const auto &alias : aliasAssigns)
            {
                const auto srcIt = drivers.find(alias.src);
                if (srcIt == drivers.end())
                {
                    continue;
                }
                if (drivers.find(alias.dst) != drivers.end())
                {
                    continue;
                }
                drivers.emplace(alias.dst, srcIt->second);
                changed = true;
            }
        }

        for (const auto &pending : pendingUnitInputs)
        {
            for (std::size_t i = 0; i < pending.inputNames.size(); ++i)
            {
                const auto signalValue = pending.operands[i];
                auto driverIt = drivers.find(signalValue);
                if (driverIt == drivers.end())
                {
                    const auto constValue = findConstValue(topGraph, signalValue);
                    if (constValue)
                    {
                        driverIt = drivers.emplace(signalValue,
                                                   DriverDesc{DriverDesc::Kind::Const, {}, {}, *constValue})
                                       .first;
                    }
                }
                if (driverIt == drivers.end())
                {
                    reportError("Unsupported top wrapper value used as unit input driver",
                                valueSymbolRequired(topGraph, signalValue));
                    result.success = false;
                    return result;
                }

                const DriverDesc &driver = driverIt->second;
                std::string edgeKind;
                switch (driver.kind)
                {
                case DriverDesc::Kind::Top:
                    edgeKind = "top_to_unit";
                    break;
                case DriverDesc::Kind::Unit:
                    edgeKind = "unit_to_unit";
                    break;
                case DriverDesc::Kind::Const:
                    edgeKind = "const_to_unit";
                    break;
                }
                appendSink(std::move(edgeKind),
                           signalValue,
                           driver,
                           SinkDesc{SinkDesc::Kind::Unit, pending.instanceName, pending.inputNames[i]});
            }
        }

        for (const auto &port : topGraph.outputPorts())
        {
            auto driverIt = drivers.find(port.value);
            if (driverIt == drivers.end())
            {
                const auto constValue = findConstValue(topGraph, port.value);
                if (constValue)
                {
                    driverIt = drivers.emplace(port.value,
                                               DriverDesc{DriverDesc::Kind::Const, {}, {}, *constValue})
                                   .first;
                }
            }
            if (driverIt == drivers.end())
            {
                reportError("Unsupported top wrapper value used as top output driver",
                            valueSymbolRequired(topGraph, port.value));
                result.success = false;
                return result;
            }

            const DriverDesc &driver = driverIt->second;
            if (driver.kind != DriverDesc::Kind::Unit)
            {
                reportError("Top outputs must be driven by unit outputs in the initial serial-semantics backend",
                            port.name);
                result.success = false;
                return result;
            }
            appendSink("unit_to_top", port.value, driver, SinkDesc{SinkDesc::Kind::Top, {}, port.name});
        }

        std::unordered_set<UnitDriverKey, UnitDriverKeyHash> earlyDriverKeys;
        for (const auto &edge : manifest.connections)
        {
            if (edge.kind == "unit_to_unit" && edge.driver.effectDerived)
            {
                if (edge.driver.stateDerived)
                {
                    reportError("Cross-unit output mixes result-producing effect and state provenance",
                                edge.driver.instanceName + "." + edge.driver.portName);
                    result.success = false;
                    return result;
                }
                earlyDriverKeys.insert(UnitDriverKey{edge.driver.instanceName, edge.driver.portName});
            }
        }
        std::unordered_set<std::string> earlyInstances;
        for (const auto &driverKey : earlyDriverKeys)
        {
            earlyInstances.insert(driverKey.instanceName);
        }
        for (auto &unit : manifest.units)
        {
            unit.phase = earlyInstances.contains(unit.instanceName) ? ManifestUnit::Phase::Early
                                                                   : ManifestUnit::Phase::Normal;
        }
        for (const auto &edge : manifest.connections)
        {
            if (edge.kind != "unit_to_unit" || earlyInstances.contains(edge.driver.instanceName))
            {
                continue;
            }
            for (const auto &sink : edge.sinks)
            {
                if (sink.kind == SinkDesc::Kind::Unit && earlyInstances.contains(sink.instanceName))
                {
                    reportError("Normal unit output feeds an early unit",
                                edge.driver.instanceName + "." + edge.driver.portName + " -> " +
                                    sink.instanceName + "." + sink.portName);
                    result.success = false;
                    return result;
                }
            }
        }
        for (auto &edge : manifest.connections)
        {
            if (edge.driver.kind != DriverDesc::Kind::Unit ||
                !earlyDriverKeys.contains(UnitDriverKey{edge.driver.instanceName, edge.driver.portName}))
            {
                continue;
            }
            for (const auto &sink : edge.sinks)
            {
                if (sink.kind == SinkDesc::Kind::Unit && earlyInstances.contains(sink.instanceName))
                {
                    reportError("Early effect edge targets another early unit",
                                edge.driver.instanceName + "." + edge.driver.portName + " -> " +
                                    sink.instanceName + "." + sink.portName);
                    result.success = false;
                    return result;
                }
            }
            edge.publishPhase = ManifestEdge::PublishPhase::EarlyEffect;
        }

        const char *reuseUnitsEnv = grhSim ? std::getenv("WOLVRIX_REPCUT_REUSE_UNITS_DIR") : nullptr;
        const std::filesystem::path reuseUnitsDir =
            (reuseUnitsEnv != nullptr && *reuseUnitsEnv != '\0')
                ? std::filesystem::path(reuseUnitsEnv)
                : std::filesystem::path{};
        const auto inputDirtyTrackingAttribute = options.attributes.find("input_dirty_tracking");
        const bool inputDirtyTracking = grhSim &&
            (inputDirtyTrackingAttribute != options.attributes.end()
             ? (inputDirtyTrackingAttribute->second == "1" ||
               inputDirtyTrackingAttribute->second == "true" ||
               inputDirtyTrackingAttribute->second == "yes" ||
               inputDirtyTrackingAttribute->second == "on")
             : environmentFlag("WOLVRIX_GRHSIM_INPUT_DIRTY_TRACKING"));
        const auto outputOption = options.attributes.find("output_dirty_tracking");
        const bool outputDirtyTracking = grhSim && (outputOption != options.attributes.end()
            ? (outputOption->second == "1" || outputOption->second == "true" || outputOption->second == "on")
            : (std::getenv("WOLVRIX_GRHSIM_OUTPUT_DIRTY_TRACKING") == nullptr ||
               environmentFlag("WOLVRIX_GRHSIM_OUTPUT_DIRTY_TRACKING")));
        const auto parseRepcutBoolAttr = [&](const char *attrKey, const char *envName)
        {
            if (const auto it = options.attributes.find(attrKey); it != options.attributes.end())
            {
                return it->second == "1" || it->second == "true" ||
                       it->second == "yes" || it->second == "on";
            }
            return environmentFlag(envName);
        };
        const bool repcutFuseLoadEpoch =
            grhSim && parseRepcutBoolAttr("repcut_fuse_load_epoch", "WOLVRIX_REPCUT_FUSE_LOAD_EPOCH");
        const bool repcutSkipEmptyUpdate =
            grhSim && outputDirtyTracking &&
            parseRepcutBoolAttr("repcut_skip_empty_update", "WOLVRIX_REPCUT_SKIP_EMPTY_UPDATE");
        const bool sparseBatchDispatch =
            grhSim && parseRepcutBoolAttr("sparse_batch_dispatch", "WOLVRIX_GRHSIM_SPARSE_BATCH_DISPATCH");
        const bool repcutInputSummary =
            grhSim && parseRepcutBoolAttr("repcut_input_summary", "WOLVRIX_REPCUT_INPUT_SUMMARY");
        const bool mux1hTableRead =
            grhSim && parseRepcutBoolAttr("mux1h_table_read", "WOLVRIX_GRHSIM_MUX1H_TABLE_READ");
        const bool repcutDeferNegedge =
            grhSim && parseRepcutBoolAttr("repcut_defer_negedge", "WOLVRIX_REPCUT_DEFER_NEGEDGE");
        const bool repcutSingleEvalFused =
            grhSim && parseRepcutBoolAttr("repcut_single_eval_fused", "WOLVRIX_REPCUT_SINGLE_EVAL_FUSED");
        const bool repcutTscTiming =
            grhSim && parseRepcutBoolAttr("repcut_tsc_timing", "WOLVRIX_REPCUT_TSC_TIMING");
        const bool repcutReceiverPull =
            grhSim && parseRepcutBoolAttr("repcut_receiver_pull", "WOLVRIX_REPCUT_RECEIVER_PULL");
        const bool explicitBitmaskBoundary =
            options.attributes.contains("repcut_bitmask_boundary") ||
            (std::getenv("WOLVRIX_REPCUT_BITMASK_BOUNDARY") != nullptr &&
             *std::getenv("WOLVRIX_REPCUT_BITMASK_BOUNDARY") != '\0');
        bool repcutBitmaskBoundary =
            grhSim && parseRepcutBoolAttr("repcut_bitmask_boundary", "WOLVRIX_REPCUT_BITMASK_BOUNDARY");
        const bool tzcntComputeDispatch =
            grhSim && parseRepcutBoolAttr("tzcnt_compute_dispatch", "WOLVRIX_GRHSIM_TZCNT_COMPUTE_DISPATCH");
        const bool pgoColdSplit =
            grhSim && parseRepcutBoolAttr("pgo_cold_split", "WOLVRIX_GRHSIM_PGO_COLD_SPLIT");
        const bool emitPgoProbeHooks =
            grhSim && parseRepcutBoolAttr("emit_pgo_probe_hooks", "WOLVRIX_GRHSIM_EMIT_PGO_HOOKS");
        const bool explicitCompactInputChanges =
            options.attributes.contains("compact_input_changes") ||
            (std::getenv("WOLVRIX_GRHSIM_COMPACT_INPUT_CHANGES") != nullptr &&
             *std::getenv("WOLVRIX_GRHSIM_COMPACT_INPUT_CHANGES") != '\0');
        bool compactInputChanges =
            grhSim && (explicitCompactInputChanges
                           ? parseRepcutBoolAttr("compact_input_changes", "WOLVRIX_GRHSIM_COMPACT_INPUT_CHANGES")
                           : repcutReceiverPull);
        if (inputDirtyTracking || outputDirtyTracking)
        {
            using Endpoint = std::pair<std::string, std::string>;
            std::map<Endpoint, std::size_t> writers;
            std::map<Endpoint, int64_t> uniqueReceivers, outputWidths;
            for (const auto &edge : manifest.connections)
                for (const auto &sink : edge.sinks)
                    if (sink.kind == SinkDesc::Kind::Unit) ++writers[{sink.instanceName, sink.portName}];

            for (auto &unit : manifest.units)
            {
                const auto &graph = *design.findGraph(unit.moduleGraphName);
                const auto &shim = unitShimByInstance.at(unit.instanceName);
                std::unordered_map<grh::ValueId, std::size_t, grh::ValueIdHash> aliases;
                for (const auto &port : graph.inputPorts()) ++aliases[port.value];
                for (const auto &port : graph.inputPorts())
                {
                    const auto &member = shim.inputPortByGraphName.at(port.name);
                    Endpoint endpoint{unit.instanceName, member};
                    if (writers[endpoint] == 1 && aliases[port.value] == 1)
                        uniqueReceivers.emplace(endpoint, graph.valueWidth(port.value));
                }
                for (const auto &port : graph.outputPorts())
                {
                    outputWidths[{unit.instanceName, shim.outputPortByGraphName.at(port.name)}] = graph.valueWidth(port.value);
                }
            }

            std::set<Endpoint> trackedInputs, sources, unsafeSources;
            for (const auto &edge : manifest.connections)
            {
                if (edge.kind != "unit_to_unit") continue;
                Endpoint source{edge.driver.instanceName, edge.driver.portName};
                sources.insert(source);
                for (const auto &sink : edge.sinks)
                {
                    Endpoint dest{sink.instanceName, sink.portName};
                    const auto receiver = uniqueReceivers.find(dest);
                    if (receiver == uniqueReceivers.end() || receiver->second != edge.width ||
                        outputWidths.at(source) != edge.width)
                        unsafeSources.insert(source);
                    else if (inputDirtyTracking && (outputDirtyTracking || (edge.width + 63) / 64 >= 128))
                        trackedInputs.insert(dest);
                }
            }
            for (auto &unit : manifest.units)
            {
                const auto &graph = *design.findGraph(unit.moduleGraphName);
                const auto &shim = unitShimByInstance.at(unit.instanceName);
                for (const auto &port : graph.inputPorts())
                {
                    const auto &member = shim.inputPortByGraphName.at(port.name);
                    if (trackedInputs.contains({unit.instanceName, member})) unit.trackedInputPorts.push_back(member);
                }
                for (const auto &port : graph.outputPorts())
                {
                    const auto &member = shim.outputPortByGraphName.at(port.name);
                    Endpoint source{unit.instanceName, member};
                    if (outputDirtyTracking && sources.contains(source) && !unsafeSources.contains(source))
                        unit.trackedOutputPorts.push_back(member);
                }
            }
        }
        if (grhSim)
        {
            // Adapter classes, private model classes, and the public facade
            // share the global C++ namespace even though their definitions
            // intentionally live in separate translation units. Reserve all
            // of them together rather than only uniquifying adapter names.
            std::unordered_set<std::string> usedClassNames = {
                "WolviRepCutGrhSimSim", "GrhSIM_" + manifest.topModule};
            std::unordered_set<std::string> usedOutputNames = {
                "wolvi_repcut_grhsim_sim.h", "grhsim_" + manifest.topModule + ".hpp"};
            for (auto &unit : manifest.units)
            {
                const std::string base = sanitizeIdentifier("G" + unit.instanceName);
                for (std::size_t suffix = 0;; ++suffix)
                {
                    const std::string adapterName = suffix == 0 ? base : base + "_" + std::to_string(suffix);
                    const std::string modelName = adapterName + "_model";
                    const std::string modelClass = "GrhSIM_" + modelName;
                    // These are all headers emitted by EmitGrhSimCpp and
                    // flattened by emitGrhSimRepCutUnit, plus the adapter's
                    // own files. In particular, a top ending in _runtime
                    // must not overwrite a private model runtime header.
                    const std::array<std::string, 4> outputNames = {
                        adapterName + ".h", adapterName + ".cpp",
                        "grhsim_" + modelName + ".hpp",
                        "grhsim_" + modelName + "_runtime.hpp"};
                    if (design.findGraph(modelName) != nullptr ||
                        usedClassNames.contains(adapterName) || usedClassNames.contains(modelClass) ||
                        std::any_of(outputNames.begin(), outputNames.end(), [&](const auto &name) {
                            return usedOutputNames.contains(name);
                        }))
                    {
                        continue;
                    }
                    unit.backendModelName = adapterName;
                    usedClassNames.insert(adapterName);
                    usedClassNames.insert(modelClass);
                    usedOutputNames.insert(outputNames.begin(), outputNames.end());
                    break;
                }
            }
        }
        const bool receiverPullEligible = isManifestReceiverPullEligible(
            manifest,
            grhSim,
            repcutReceiverPull,
            inputDirtyTracking,
            repcutFuseLoadEpoch,
            repcutSkipEmptyUpdate,
            repcutInputSummary);
        DeferNegedgePlan deferNegedgePlan;
        if (grhSim && repcutDeferNegedge && repcutFuseLoadEpoch && repcutSkipEmptyUpdate && repcutInputSummary)
        {
            deferNegedgePlan = buildDeferNegedgePlan(
                design, manifest, unitShimByInstance, repcutSingleEvalFused, inputDirtyTracking);
        }
        if (grhSim && !reuseUnitsDir.empty())
        {
            const std::filesystem::path reuseMakefilePath = reuseUnitsDir / "Makefile";
            std::ifstream reuseMakefile(reuseMakefilePath);
            if (!reuseMakefile)
            {
                reportError("Failed to open WOLVRIX_REPCUT_REUSE_UNITS_DIR Makefile", reuseMakefilePath.string());
                result.success = false;
                return result;
            }
            for (const auto &unit : manifest.units)
            {
                const auto hdrPath = reuseUnitsDir / (unit.backendModelName + ".h");
                if (!std::filesystem::exists(hdrPath))
                {
                    reportError("Missing unit adapter header in WOLVRIX_REPCUT_REUSE_UNITS_DIR", hdrPath.string());
                    result.success = false;
                    return result;
                }
                const bool checkFusedHdr =
                    deferNegedgePlan.singleEvalFusedClockShimPortByInstance.contains(unit.instanceName);
                const bool checkBitmaskHdr =
                    receiverPullEligible && (!unit.trackedInputPorts.empty() || !unit.trackedOutputPorts.empty());
                if ((inputDirtyTracking && !unit.trackedInputPorts.empty() && !explicitCompactInputChanges) ||
                    checkFusedHdr || checkBitmaskHdr)
                {
                    std::ifstream hdrIn(hdrPath);
                    std::string hdrContent((std::istreambuf_iterator<char>(hdrIn)),
                                           std::istreambuf_iterator<char>());
                    if (checkBitmaskHdr && !explicitBitmaskBoundary)
                    {
                        if (hdrContent.find("input_change_words_") != std::string::npos ||
                            hdrContent.find("output_change_words_") != std::string::npos)
                        {
                            repcutBitmaskBoundary = true;
                        }
                        else if (hdrContent.find("input_changes_") != std::string::npos ||
                                 hdrContent.find("output_changes_") != std::string::npos)
                        {
                            repcutBitmaskBoundary = false;
                        }
                    }
                    if (inputDirtyTracking && !unit.trackedInputPorts.empty() && !explicitCompactInputChanges)
                    {
                        const std::string stridedDecl =
                            "std::array<std::int8_t, " + std::to_string(unit.trackedInputPorts.size() * 64u) +
                            "> input_changes_";
                        const std::string compactDecl =
                            "std::array<std::int8_t, " + std::to_string(unit.trackedInputPorts.size()) +
                            "> input_changes_";
                        if (hdrContent.find(stridedDecl) != std::string::npos)
                        {
                            compactInputChanges = false;
                        }
                        else if (hdrContent.find(compactDecl) != std::string::npos)
                        {
                            compactInputChanges = true;
                        }
                    }
                    if (checkFusedHdr && hdrContent.find("eval_fused_posedge_repcut(") == std::string::npos)
                    {
                        deferNegedgePlan.singleEvalFusedClockShimPortByInstance.erase(unit.instanceName);
                    }
                }
            }
            const std::string wrapperPrefix = "wolvi_repcut_grhsim_sim";
            const std::string facadeFilename = "grhsim_" + manifest.topModule + ".hpp";
            const std::string archiveFilename = "libgrhsim_" + manifest.topModule + ".a";
            std::string line;
            bool foundSrcs = false;
            while (std::getline(reuseMakefile, line))
            {
                if (line.rfind("SRCS :=", 0) == 0)
                {
                    foundSrcs = true;
                    std::istringstream iss(line.substr(7));
                    std::string srcName;
                    while (iss >> srcName)
                    {
                        if (srcName.rfind(wrapperPrefix, 0) == 0)
                        {
                            continue;
                        }
                        result.artifacts.push_back((packageDir / srcName).string());
                    }
                    break;
                }
            }
            if (!foundSrcs)
            {
                reportError("Failed to parse SRCS from WOLVRIX_REPCUT_REUSE_UNITS_DIR Makefile", reuseMakefilePath.string());
                result.success = false;
                return result;
            }
            std::filesystem::create_directories(packageDir);
            const auto absReuseDir = std::filesystem::canonical(reuseUnitsDir);
            for (const auto &entry : std::filesystem::directory_iterator(absReuseDir))
            {
                const std::string fname = entry.path().filename().string();
                if (fname == "Makefile" || fname == facadeFilename || fname == archiveFilename ||
                    fname.rfind(wrapperPrefix, 0) == 0)
                {
                    continue;
                }
                const auto dstPath = packageDir / fname;
                std::error_code ec;
                if (std::filesystem::exists(std::filesystem::symlink_status(dstPath, ec)))
                {
                    std::filesystem::remove_all(dstPath, ec);
                    ec.clear();
                }
                if (entry.is_directory())
                {
                    std::filesystem::create_directory_symlink(entry.path(), dstPath, ec);
                }
                else
                {
                    std::filesystem::create_symlink(entry.path(), dstPath, ec);
                }
                if (ec)
                {
                    reportError("Failed to symlink reused unit artifact: " + ec.message(), dstPath.string());
                    result.success = false;
                    return result;
                }
            }
        }
        else if (grhSim)
        {
            const std::size_t numUnits = manifest.units.size();
            std::vector<const wolvrix::lib::grh::Graph *> unitGraphs(numUnits, nullptr);
            std::vector<std::vector<std::string>> unitReachableNames(numUnits);
            for (std::size_t u = 0; u < numUnits; ++u)
            {
                const auto *unitGraph = design.findGraph(manifest.units[u].moduleGraphName);
                if (!unitGraph)
                {
                    reportError("Unit graph missing while generating GrhSIM unit", manifest.units[u].moduleGraphName);
                    result.success = false;
                    return result;
                }
                unitGraphs[u] = unitGraph;
                const std::array<const wolvrix::lib::grh::Graph *, 1> unitTop = {unitGraph};
                for (const auto *rg : reachableGraphsFromTops(design, unitTop))
                {
                    if (rg)
                    {
                        (void)rg->operations();
                        (void)rg->values();
                        (void)rg->inputPorts();
                        (void)rg->outputPorts();
                        (void)rg->inoutPorts();
                        unitReachableNames[u].push_back(rg->symbol());
                    }
                }
            }

            std::filesystem::create_directories(packageDir / "grhsim");
            std::size_t availThreads = std::max<std::size_t>(1, std::thread::hardware_concurrency());
#if defined(__linux__)
            cpu_set_t mask;
            CPU_ZERO(&mask);
            if (sched_getaffinity(0, sizeof(mask), &mask) == 0)
            {
                const int cnt = CPU_COUNT(&mask);
                if (cnt > 0)
                {
                    availThreads = static_cast<std::size_t>(cnt);
                }
            }
#endif
            if (const char *jobsEnv = std::getenv("WOLVRIX_REPCUT_EMIT_JOBS"); jobsEnv != nullptr && *jobsEnv != '\0')
            {
                const long parsed = std::strtol(jobsEnv, nullptr, 10);
                if (parsed > 0)
                {
                    availThreads = static_cast<std::size_t>(parsed);
                }
            }
            const std::size_t workerCount = std::max<std::size_t>(1, std::min(numUnits, availThreads));
            std::vector<std::size_t> unitOrder(numUnits);
            for (std::size_t i = 0; i < numUnits; ++i)
            {
                unitOrder[i] = i;
            }
            std::stable_sort(unitOrder.begin(), unitOrder.end(), [&](std::size_t lhs, std::size_t rhs) {
                return unitGraphs[lhs]->operations().size() > unitGraphs[rhs]->operations().size();
            });
            std::size_t medianUnitOps = 0;
            if (!unitOrder.empty())
            {
                medianUnitOps = unitGraphs[unitOrder[unitOrder.size() / 2]]->operations().size();
            }
            const bool explicitInnerParallelism =
                options.attributes.find("emit_parallelism") != options.attributes.end() ||
                (std::getenv("WOLVRIX_GRHSIM_EMIT_PARALLELISM") != nullptr &&
                 *std::getenv("WOLVRIX_GRHSIM_EMIT_PARALLELISM") != '\0');
            const std::size_t defaultInnerParallelism =
                std::clamp<std::size_t>(availThreads / workerCount, 1, 2);
            const std::size_t heavyInnerParallelism =
                std::min<std::size_t>(16, std::max<std::size_t>(defaultInnerParallelism, availThreads / 2));

            std::vector<EmitResult> unitResults(numUnits);
            std::vector<EmitDiagnostics> unitDiagnostics(numUnits);
            std::vector<std::string> unitExceptionMessages(numUnits);
            std::atomic<std::size_t> nextUnit{0};
            std::atomic<bool> anyFailed{false};

            auto runWorker = [&]()
            {
                for (;;)
                {
                    if (anyFailed.load(std::memory_order_relaxed))
                    {
                        return;
                    }
                    const std::size_t orderIdx = nextUnit.fetch_add(1, std::memory_order_relaxed);
                    if (orderIdx >= numUnits)
                    {
                        return;
                    }
                    const std::size_t u = unitOrder[orderIdx];
                    try
                    {
                        const auto &unit = manifest.units[u];
                        const auto *unitGraph = unitGraphs[u];
                        std::vector<detail::GrhSimRepCutPort> ports;
                        const auto &shim = unitShimByInstance.at(unit.instanceName);
                        for (const auto &port : unitGraph->inputPorts())
                            ports.push_back({port.name, shim.inputPortByGraphName.at(port.name),
                                             unitGraph->valueWidth(port.value), true});
                        for (const auto &port : unitGraph->outputPorts())
                            ports.push_back({port.name, shim.outputPortByGraphName.at(port.name),
                                             unitGraph->valueWidth(port.value), false});
                        EmitOptions modelOptions = options;
                        if (!explicitInnerParallelism)
                        {
                            const bool isHeavyUnit =
                                (numUnits >= 4 && medianUnitOps > 0 &&
                                 unitGraph->operations().size() > medianUnitOps * 2);
                            modelOptions.attributes["emit_parallelism"] =
                                std::to_string(isHeavyUnit ? heavyInnerParallelism : defaultInnerParallelism);
                        }
                        modelOptions.attributes["input_dirty_tracking"] = unit.trackedInputPorts.empty() ? "0" : "1";
                        modelOptions.attributes.erase("tracked_input_ports");
                        if (!unit.trackedInputPorts.empty())
                        {
                            std::string names;
                            for (const auto &member : unit.trackedInputPorts)
                            {
                                if (!names.empty()) names += ',';
                                names += member;
                            }
                            modelOptions.attributes["tracked_input_ports"] = names;
                        }
                        std::string trackedOutputs;
                        for (const auto &member : unit.trackedOutputPorts)
                        {
                            if (!trackedOutputs.empty()) trackedOutputs += ',';
                            trackedOutputs += member;
                        }
                        modelOptions.attributes["tracked_output_ports"] = trackedOutputs;
                        modelOptions.attributes["sender_change_tracking"] = outputDirtyTracking ? "1" : "0";
                        if (repcutSkipEmptyUpdate)
                        {
                            modelOptions.attributes["repcut_skip_empty_update"] = "1";
                        }
                        if (sparseBatchDispatch)
                        {
                            modelOptions.attributes["sparse_batch_dispatch"] = "1";
                        }
                        if (repcutInputSummary)
                        {
                            modelOptions.attributes["repcut_input_summary"] = "1";
                        }
                        if (mux1hTableRead)
                        {
                            modelOptions.attributes["mux1h_table_read"] = "1";
                        }
                        if (compactInputChanges)
                        {
                            modelOptions.attributes["compact_input_changes"] = "1";
                        }
                        modelOptions.attributes["repcut_bitmask_boundary"] =
                            (receiverPullEligible && repcutBitmaskBoundary) ? "1" : "0";
                        if (tzcntComputeDispatch)
                        {
                            modelOptions.attributes["tzcnt_compute_dispatch"] = "1";
                        }
                        if (pgoColdSplit)
                        {
                            modelOptions.attributes["pgo_cold_split"] = "1";
                        }
                        if (const auto pgoPathIt = options.attributes.find("pgo_profile_path");
                            pgoPathIt != options.attributes.end() && !pgoPathIt->second.empty())
                        {
                            modelOptions.attributes["pgo_profile_path"] = pgoPathIt->second;
                        }
                        if (emitPgoProbeHooks)
                        {
                            modelOptions.attributes["emit_pgo_probe_hooks"] = "1";
                            modelOptions.attributes["pgo_part_index"] = std::to_string(u);
                        }
                        modelOptions.attributes.erase("fused_posedge_clock_port");
                        if (const auto fusedClkIt =
                                deferNegedgePlan.singleEvalFusedClockShimPortByInstance.find(unit.instanceName);
                            fusedClkIt != deferNegedgePlan.singleEvalFusedClockShimPortByInstance.end())
                        {
                            modelOptions.attributes["fused_posedge_clock_port"] = fusedClkIt->second;
                        }
                        wolvrix::lib::grh::Design unitDesign = design.cloneSubdesign(unitReachableNames[u]);
                        unitResults[u] = detail::emitGrhSimRepCutUnit(
                            unitDesign, unit.moduleGraphName, unit.backendModelName, ports,
                            packageDir, modelOptions, &unitDiagnostics[u]);
                        if (!unitResults[u].success)
                        {
                            anyFailed.store(true, std::memory_order_relaxed);
                        }
                    }
                    catch (const std::exception &ex)
                    {
                        unitExceptionMessages[u] = ex.what();
                        anyFailed.store(true, std::memory_order_relaxed);
                    }
                    catch (...)
                    {
                        unitExceptionMessages[u] = "unknown exception during parallel unit emission";
                        anyFailed.store(true, std::memory_order_relaxed);
                    }
                }
            };

            if (workerCount <= 1)
            {
                runWorker();
            }
            else
            {
                std::vector<std::thread> workers;
                workers.reserve(workerCount - 1);
                for (std::size_t t = 1; t < workerCount; ++t)
                {
                    workers.emplace_back(runWorker);
                }
                runWorker();
                for (auto &w : workers)
                {
                    w.join();
                }
            }

            for (std::size_t u = 0; u < numUnits; ++u)
            {
                if (diagnostics() != nullptr)
                {
                    for (const auto &msg : unitDiagnostics[u].messages())
                    {
                        switch (msg.kind)
                        {
                        case EmitDiagnosticKind::Error: diagnostics()->error(msg.message, msg.context); break;
                        case EmitDiagnosticKind::Warning: diagnostics()->warning(msg.message, msg.context); break;
                        case EmitDiagnosticKind::Info: diagnostics()->info(msg.message, msg.context); break;
                        case EmitDiagnosticKind::Debug: diagnostics()->debug(msg.message, msg.context); break;
                        }
                    }
                }
                if (!unitExceptionMessages[u].empty())
                {
                    reportError(unitExceptionMessages[u], manifest.units[u].instanceName);
                    result.success = false;
                    return result;
                }
                if (!unitResults[u].success)
                {
                    result.success = false;
                    return result;
                }
                result.artifacts.insert(result.artifacts.end(),
                                        unitResults[u].artifacts.begin(),
                                        unitResults[u].artifacts.end());
            }
        }
        else
        {
        for (const auto &unit : manifest.units)
        {
            const auto *unitGraph = design.findGraph(unit.moduleGraphName);
            if (!unitGraph)
            {
                reportError("Unit graph missing while generating Verilator file list", unit.moduleGraphName);
                result.success = false;
                return result;
            }
            const std::array<const wolvrix::lib::grh::Graph *, 1> unitTopGraphs = {unitGraph};
            const auto reachableForUnit = reachableGraphsFromTops(design, unitTopGraphs);
            const std::filesystem::path fileListPath = packageDir / "verilate" / (unit.instanceName + ".f");
            auto fileListStream = openOutputFile(fileListPath);
            if (!fileListStream)
            {
                result.success = false;
                return result;
            }

            *fileListStream << (packageDir / unit.sourceSv).generic_string() << '\n';
            for (const auto *reachableGraph : reachableForUnit)
            {
                if (!reachableGraph)
                {
                    continue;
                }
                auto emittedNameIt = emittedModuleNameByGraph.find(reachableGraph->symbol());
                if (emittedNameIt == emittedModuleNameByGraph.end())
                {
                    continue;
                }
                *fileListStream << (packageDir / "sv" / (emittedNameIt->second + ".sv")).generic_string() << '\n';
            }
            result.artifacts.push_back(fileListPath.string());
        }
        }

        if (grhSim && repcutDeferNegedge && repcutFuseLoadEpoch && repcutSkipEmptyUpdate && repcutInputSummary)
        {
            if (diagnostics() != nullptr)
            {
                std::ostringstream msg;
                msg << "GrhSIM RepCut defer-negedge: enabled=" << (deferNegedgePlan.enabled ? 1 : 0)
                    << " clock=" << (deferNegedgePlan.clockTopPort.empty() ? "none" : deferNegedgePlan.clockTopPort)
                    << " units=" << manifest.units.size()
                    << " single_eval_units=" << deferNegedgePlan.singleEvalFusedClockShimPortByInstance.size()
                    << " neg_u2u_edges=" << deferNegedgePlan.negMutableConnectionIndices.size()
                    << " slice_guards=" << deferNegedgePlan.rawSliceGuardCount
                    << " port_guards=" << deferNegedgePlan.portGuards.size()
                    << " word_guards=" << deferNegedgePlan.wordGuards.size()
                    << " guarded_u2u_edges=" << deferNegedgePlan.guardedEdges;
                diagnostics()->info(msg.str());
            }
        }

        const std::string wrapperStem = grhSim ? "wolvi_repcut_grhsim_sim" : "wolvi_repcut_verilator_sim";
        bool receiverPullActive = false;
        const bool repcutBitmaskBoundaryActive = receiverPullEligible && repcutBitmaskBoundary;
        const WrapperCode wrapperCode = generatePartitionedWrapperCode(
            manifest,
            grhSim,
            inputDirtyTracking,
            repcutFuseLoadEpoch,
            repcutSkipEmptyUpdate,
            repcutInputSummary,
            repcutTscTiming,
            deferNegedgePlan,
            compactInputChanges,
            repcutReceiverPull,
            &receiverPullActive,
            emitPgoProbeHooks,
            repcutBitmaskBoundaryActive,
            grhSim && parseRepcutBoolAttr("repcut_retain_broadcast", "WOLVRIX_REPCUT_RETAIN_BROADCAST"));
        if (repcutReceiverPull && diagnostics() != nullptr)
        {
            std::ostringstream msg;
            msg << "GrhSIM RepCut receiver-pull: enabled=" << (receiverPullActive ? 1 : 0)
                << " compact_input_changes=" << (compactInputChanges ? 1 : 0)
                << " units=" << manifest.units.size()
                << " bitmask_boundary=" << (repcutBitmaskBoundaryActive ? 1 : 0);
            diagnostics()->info(msg.str());
        }
        std::error_code cleanupEc;
        std::filesystem::remove(packageDir / "partitioned_wrapper.h", cleanupEc);
        cleanupEc.clear();
        std::filesystem::remove(packageDir / "partitioned_wrapper.cpp", cleanupEc);
        cleanupEc.clear();
        std::filesystem::remove(packageDir / (wrapperStem + ".cpp"), cleanupEc);
        cleanupEc.clear();
        if (std::filesystem::exists(packageDir, cleanupEc))
        {
            for (const auto &entry : std::filesystem::directory_iterator(packageDir, cleanupEc))
            {
                if (cleanupEc)
                {
                    break;
                }
                if (!entry.is_regular_file())
                {
                    continue;
                }
                const std::string filename = entry.path().filename().string();
                if (filename.rfind(wrapperStem + "_", 0) != 0 ||
                    entry.path().extension() != ".cpp")
                {
                    continue;
                }
                std::filesystem::remove(entry.path(), cleanupEc);
                cleanupEc.clear();
            }
        }
        const std::filesystem::path wrapperHeaderPath = packageDir / (wrapperStem + ".h");
        auto wrapperHeaderStream = openOutputFile(wrapperHeaderPath);
        if (!wrapperHeaderStream)
        {
            result.success = false;
            return result;
        }
        *wrapperHeaderStream << wrapperCode.header;
        result.artifacts.push_back(wrapperHeaderPath.string());

        std::vector<std::string> wrapperSourceNames;
        wrapperSourceNames.reserve(wrapperCode.sources.size());
        for (const auto &sourceFile : wrapperCode.sources)
        {
            const std::filesystem::path wrapperSourcePath = packageDir / sourceFile.filename;
            auto wrapperSourceStream = openOutputFile(wrapperSourcePath);
            if (!wrapperSourceStream)
            {
                result.success = false;
                return result;
            }
            *wrapperSourceStream << sourceFile.contents;
            result.artifacts.push_back(wrapperSourcePath.string());
            wrapperSourceNames.push_back(sourceFile.filename);
        }

        if (grhSim)
        {
            // Keep the explicit source list: never compile stale units left by a
            // previous partition count, and never merge model runtime headers.
            std::vector<std::string> sourceNames;
            std::unordered_set<std::string> seenSourceNames;
            for (const auto &artifact : result.artifacts)
            {
                const std::filesystem::path path(artifact);
                if (path.extension() != ".cpp") continue;
                const auto sourceName = path.filename().generic_string();
                if (seenSourceNames.insert(sourceName).second)
                    sourceNames.push_back(sourceName);
            }
            const auto facadePath = packageDir / ("grhsim_" + manifest.topModule + ".hpp");
            auto facade = openOutputFile(facadePath);
            const auto makefilePath = packageDir / "Makefile";
            auto makefile = openOutputFile(makefilePath);
            if (!facade || !makefile) { result.success = false; return result; }
            *facade << generateGrhSimFacade(manifest);
            *makefile << generateGrhSimMakefile(manifest, sourceNames);
            result.artifacts.push_back(facadePath.string());
            result.artifacts.push_back(makefilePath.string());
            const auto pgoManifestPath = packageDir / "pgo_layout_manifest.json";
            if (emitPgoProbeHooks)
            {
                auto pgoManifest = openOutputFile(pgoManifestPath);
                if (!pgoManifest) { result.success = false; return result; }
                *pgoManifest << "{\n"
                             << "  \"schema_version\": 1,\n"
                             << "  \"format\": \"GRHSIM_PGOL_1\",\n"
                             << "  \"top_module\": \"" << manifest.topModule << "\",\n"
                             << "  \"num_parts\": " << manifest.units.size() << ",\n"
                             << "  \"common_cpp\": \"" << wrapperStem << "_common.cpp\",\n"
                             << "  \"parts\": [\n";
                for (std::size_t u = 0; u < manifest.units.size(); ++u)
                {
                    const auto &unit = manifest.units[u];
                    const std::string modelName = unit.backendModelName + "_model";
                    *pgoManifest << "    {\n"
                                 << "      \"part\": " << u << ",\n"
                                 << "      \"instance_name\": \"" << unit.instanceName << "\",\n"
                                 << "      \"adapter_name\": \"" << unit.backendModelName << "\",\n"
                                 << "      \"model_name\": \"" << modelName << "\",\n"
                                 << "      \"layout_file\": \"grhsim_" << modelName << "_pgo_layout.bin\",\n"
                                 << "      \"ids_header\": \"grhsim_" << modelName << "_pgo_ids.hpp\"\n"
                                 << "    }" << (u + 1 < manifest.units.size() ? "," : "") << "\n";
                }
                *pgoManifest << "  ]\n"
                             << "}\n";
                result.artifacts.push_back(pgoManifestPath.string());
            }
            else
            {
                std::error_code pgoCleanEc;
                std::filesystem::remove(pgoManifestPath, pgoCleanEc);
            }
            return result;
        }

        const BuildGlueCode buildGlue = generateBuildGlueCode(manifest, wrapperSourceNames);

        const std::filesystem::path smokeMainPath = packageDir / "partitioned_smoke_main.cpp";
        auto smokeMainStream = openOutputFile(smokeMainPath);
        if (!smokeMainStream)
        {
            result.success = false;
            return result;
        }
        *smokeMainStream << buildGlue.smokeMain;
        result.artifacts.push_back(smokeMainPath.string());

        const std::filesystem::path unitsMkPath = packageDir / "units.mk";
        auto unitsMkStream = openOutputFile(unitsMkPath);
        if (!unitsMkStream)
        {
            result.success = false;
            return result;
        }
        *unitsMkStream << buildGlue.unitsMk;
        result.artifacts.push_back(unitsMkPath.string());

        const std::filesystem::path makefilePath = packageDir / "Makefile";
        auto makefileStream = openOutputFile(makefilePath);
        if (!makefileStream)
        {
            result.success = false;
            return result;
        }
        *makefileStream << buildGlue.makefile;
        result.artifacts.push_back(makefilePath.string());

        return result;
    }

} // namespace wolvrix::lib::emit
