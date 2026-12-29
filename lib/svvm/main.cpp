#include "runtime.hpp"
#include "slang/driver/Driver.h"
#include <charconv>
#include <fstream>

int svvmMain(int argc, char** argv) {
    try {
        slang::driver::Driver driver;
        driver.addStandardArgs();
        std::vector<const char*> libs;
        std::vector<std::string> dutPaths;
        const char* plan = nullptr;
        bool checkPlan = false;
        const char* replay = nullptr;
        const char* debugDir = nullptr;
        bool zeroUnknownInputs = false;
        unsigned seed = 1;
        std::optional<uint64_t> initSeed;
        bool randomizeInitialX = false;
        uint64_t maxSteps = 50000000;
        auto parseNumber = [](std::string_view text, auto& value) {
            auto* end = text.data() + text.size();
            auto result = std::from_chars(text.data(), end, value);
            if (result.ec != std::errc{} || result.ptr != end)
                throw std::runtime_error("invalid unsigned integer " + std::string(text));
        };
        int end = 1;
        int count = 1;
        for (; end < argc && std::string_view(argv[end]) != "--"; ++end) {
            if (std::string_view(argv[end]) == "--x-input-zero") {
                zeroUnknownInputs = true;
            } else if (std::string_view(argv[end]) == "--dut") {
                if (++end >= argc) throw std::runtime_error("--dut requires an instance path");
                dutPaths.emplace_back(argv[end]);
            } else if (std::string_view(argv[end]) == "--partition" ||
                       std::string_view(argv[end]) == "--check-partition") {
                checkPlan = std::string_view(argv[end]) == "--check-partition";
                if (++end >= argc || plan) throw std::runtime_error("expected one partition file");
                plan = argv[end];
            } else if (std::string_view(argv[end]) == "--sv-lib") {
                if (++end >= argc) throw std::runtime_error("--sv-lib requires a path");
                libs.push_back(argv[end]);
            } else if (std::string_view(argv[end]) == "--debug-dir") {
                if (++end >= argc || debugDir) throw std::runtime_error("expected one --debug-dir path");
                debugDir = argv[end];
            } else if (std::string_view(argv[end]) == "--random-replay") {
                if (++end >= argc || replay) throw std::runtime_error("expected one --random-replay path");
                replay = argv[end];
            } else if (std::string_view(argv[end]) == "--seed") {
                if (++end >= argc) throw std::runtime_error("--seed requires an integer");
                parseNumber(argv[end], seed);
            } else if (std::string_view(argv[end]) == "--init-seed" ||
                       std::string_view(argv[end]) == "--initial-x-seed") {
                if (initSeed)
                    throw std::runtime_error("expected one --init-seed integer or one --initial-x-seed integer");
                randomizeInitialX = std::string_view(argv[end]) == "--initial-x-seed";
                if (++end >= argc)
                    throw std::runtime_error(randomizeInitialX ? "expected one --initial-x-seed integer"
                                                              : "expected one --init-seed integer");
                parseNumber(argv[end], initSeed.emplace());
            } else if (std::string_view(argv[end]) == "--max-steps") {
                if (++end >= argc) throw std::runtime_error("--max-steps requires an integer");
                parseNumber(argv[end], maxSteps);
            } else
                argv[count++] = argv[end];
        }
        if (!driver.parseCommandLine(count, argv) || !driver.processOptions() || !driver.parseAllSources())
            return 2;
        auto compilation = driver.createCompilation();
        driver.reportCompilation(*compilation, true);
        if (!driver.reportDiagnostics(true)) return 2;
        wolvrix::svvm::runtime::Runtime vm(driver.sourceManager, *compilation);
        if (plan || !dutPaths.empty()) vm.selectDuts(dutPaths, plan, checkPlan);
        if (plan && !checkPlan) return 0;
        vm.random.seed(seed);
        if (debugDir) vm.debugDir = debugDir;
        vm.initSeed = initSeed;
        vm.randomizeInitialX = randomizeInitialX;
        vm.zeroUnknownInputs = zeroUnknownInputs;
        vm.maxSteps = maxSteps;
        if (replay) {
            vm.replay = true;
            std::ifstream stream(replay);
            if (!stream) throw std::runtime_error("cannot open random replay file");
            std::string token;
            while (stream >> token) {
                uint64_t solution;
                parseNumber(token, solution);
                vm.solutions.push_back(solution);
            }
        }
        for (auto* lib : libs)
            vm.loadLibrary(lib);
        for (int i = end + 1; i < argc; ++i)
            vm.args.emplace_back(argv[i]);
        vm.run();
        if (!vm.solutions.empty()) throw std::runtime_error("unused replay values");
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "svvm: " << ex.what() << '\n';
        return 1;
    }
}
