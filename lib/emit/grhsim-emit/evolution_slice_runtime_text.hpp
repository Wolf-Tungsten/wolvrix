#pragma once

#include <string_view>

namespace wolvrix::lib::transform::emit {

// Only the collecting model's API translation unit needs the SQLite runtime.
inline constexpr std::string_view evolutionSliceRuntime = R"grhslice(
#include <dlfcn.h>
#include <filesystem>
#include <map>
#include <system_error>

namespace {
namespace fs = std::filesystem;
using namespace grh_evolution;

// Load the system SQLite ABI without imposing linker flags on user harnesses.
class SliceDatabase {
    struct Connection;
    struct Statement;
    struct Library {
        void* handle = ::dlopen("libsqlite3.so.0", RTLD_NOW | RTLD_LOCAL);
        ~Library() { if (handle) ::dlclose(handle); }

        template<class T>
        T load(const char* name) const {
            if (handle)
                if (auto* symbol = ::dlsym(handle, name)) return reinterpret_cast<T>(symbol);
            throw std::runtime_error(std::string("Evolution requires libsqlite3.so.0: ") + name);
        }
    } lib_;
    Connection* db_ = nullptr;
    using Release = void (*)(void*);
    using Callback = int (*)(void*, int, char**, char**);
    int (*open_)(const char*, Connection**) = lib_.load<decltype(open_)>("sqlite3_open");
    int (*close_)(Connection*) = lib_.load<decltype(close_)>("sqlite3_close");
    const char* (*error_)(Connection*) = lib_.load<decltype(error_)>("sqlite3_errmsg");
    int (*exec_)(Connection*, const char*, Callback, void*, char**) = lib_.load<decltype(exec_)>("sqlite3_exec");
    int (*prepare_)(Connection*, const char*, int, Statement**, const char**) =
        lib_.load<decltype(prepare_)>("sqlite3_prepare_v2");
    int (*number_)(Statement*, int, long long) = lib_.load<decltype(number_)>("sqlite3_bind_int64");
    int (*text_)(Statement*, int, const char*, int, Release) = lib_.load<decltype(text_)>("sqlite3_bind_text");
    int (*blob_)(Statement*, int, const void*, int, Release) = lib_.load<decltype(blob_)>("sqlite3_bind_blob");
    int (*step_)(Statement*) = lib_.load<decltype(step_)>("sqlite3_step");
    int (*reset_)(Statement*) = lib_.load<decltype(reset_)>("sqlite3_reset");
    int (*clear_)(Statement*) = lib_.load<decltype(clear_)>("sqlite3_clear_bindings");
    int (*finalize_)(Statement*) = lib_.load<decltype(finalize_)>("sqlite3_finalize");

    void check(int rc) const {
        if (rc) throw std::runtime_error(std::string("Evolution: ") + error_(db_));
    }
public:
    explicit SliceDatabase(const fs::path& file) {
        if (open_(file.c_str(), &db_)) {
            if (db_) close_(db_);
            throw std::runtime_error("cannot create Evolution " + file.string());
        }
    }
    ~SliceDatabase() { close_(db_); }
    SliceDatabase(const SliceDatabase&) = delete;

    void exec(const char* sql) { check(exec_(db_, sql, nullptr, nullptr, nullptr)); }

    class Insert {
        SliceDatabase& db_;
        Statement* stmt_ = nullptr;
    public:
        Insert(SliceDatabase& db, const char* sql) : db_(db) {
            db.check(db.prepare_(db.db_, sql, -1, &stmt_, nullptr));
        }
        ~Insert() { db_.finalize_(stmt_); }
        Insert(const Insert&) = delete;
        void number(int i, std::uint64_t value) {
            if (value > INT64_MAX) throw std::overflow_error("profile integer too large");
            db_.check(db_.number_(stmt_, i, static_cast<long long>(value)));
        }
        // SQLite borrows these buffers only until run() resets the statement.
        void text(int i, std::string_view value) {
            if (value.size() > INT32_MAX) throw std::overflow_error("profile text too large");
            db_.check(db_.text_(stmt_, i, value.data(), static_cast<int>(value.size()), nullptr));
        }
        void blob(int i, std::string_view value) {
            if (value.size() > INT32_MAX) throw std::overflow_error("profile window too large");
            db_.check(db_.blob_(stmt_, i, value.data(), static_cast<int>(value.size()), nullptr));
        }
        void run() {
            const int rc = db_.step_(stmt_);
            if (rc != 101) db_.check(rc); // SQLITE_DONE
            db_.check(db_.reset_(stmt_));
            db_.check(db_.clear_(stmt_));
        }
    };
};

struct SliceOptions {
    fs::path output, directory;
    bool disabled = false;
    std::uint64_t start = 0, length = 0;
    std::uint32_t window = 0, stride = 0;

    explicit SliceOptions(const std::vector<std::string>& forwarded) {
        constexpr std::string_view prefix = "grhsim-evolution-";
        std::map<std::string, std::string> args;
        auto parse = [&](std::string_view arg) {
            if (arg.starts_with('+')) arg.remove_prefix(1);
            if (!arg.starts_with(prefix)) return;
            arg.remove_prefix(prefix.size());
            const auto split = arg.find('=');
            const std::string key(arg.substr(0, split));
            if (split == arg.npos && key == "disable") {
                disabled = true;
                return;
            }
            if (split == arg.npos || split + 1 == arg.size())
                throw std::invalid_argument("missing Evolution argument: " + key);
            const std::string value(arg.substr(split + 1));
            if (!args.emplace(key, value).second && args.at(key) != value)
                throw std::invalid_argument("conflicting Evolution argument: " + key);
        };
        // Some harnesses only forward a fixed whitelist of plusargs.
        std::ifstream command("/proc/self/cmdline", std::ios::binary);
        for (std::string arg; std::getline(command, arg, '\0'); )
            if (arg.starts_with('+')) parse(arg);
        for (const auto& arg : forwarded) {
            auto key = std::string_view(arg).substr(arg.starts_with('+'));
            if (key.starts_with("grhsim-task-cal"))
                throw std::invalid_argument("Evolution manages task timing automatically");
            parse(key);
        }
        for (const auto& [key, value] : args) {
            if (key == "output") { output = fs::absolute(value); continue; }
            if (key == "dir") { directory = fs::absolute(value); continue; }
            std::uint64_t n = 0;
            const auto [p, ec] = std::from_chars(value.data(), value.data() + value.size(), n);
            if (ec != std::errc{} || p != value.data() + value.size() || n > INT64_MAX)
                throw std::invalid_argument("invalid Evolution parameter: " + key + "=" + value);
            if (key == "start") start = n;
            else if (key == "length") length = n;
            else if (key == "window" && n >= 1 && n <= 64) window = static_cast<std::uint32_t>(n);
            else if (key == "stride" && n >= 1 && n <= UINT32_MAX) stride = static_cast<std::uint32_t>(n);
            else throw std::invalid_argument("unknown or invalid Evolution parameter: " + key);
        }
        if (!window) window = stride ? 1 : 64;
        if (!stride) stride = window;
        if (stride < window || length > INT64_MAX - start)
            throw std::invalid_argument("Evolution requires stride >= window and a valid eval range");
        if (!output.empty() && !directory.empty())
            throw std::invalid_argument("choose either Evolution output or dir");
    }
};

// Record the execution host, which may differ from the machine that generated the model.
std::string evolutionHost() {
    std::ifstream cpu("/proc/cpuinfo");
    for (std::string line; std::getline(cpu, line); ) {
        if (!line.starts_with("model name") && !line.starts_with("Hardware")) continue;
        const auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        const auto begin = line.find_first_not_of(" \t", colon + 1);
        if (begin != std::string::npos) return line.substr(begin);
    }
    return "unknown";
}

class EvolutionSlice final : public SliceSink {
    static constexpr std::string_view suffix = ".grhsim.evolution.slice.db";
    struct Stage {
        fs::path path;
        ~Stage() {
            std::error_code error;
            if (!path.empty()) fs::remove_all(path, error);
        }
    } stage_;
    fs::path output_;
    std::unique_ptr<SliceDatabase> db_;
    std::unique_ptr<SliceDatabase::Insert> blocks_;
    SliceOptions options_;
    bool ready_ = false;

    void attachment(std::string_view name, std::string_view value) {
        SliceDatabase::Insert insert(*db_, "INSERT INTO attachment VALUES(?,?)");
        insert.text(1, name);
        insert.text(2, value);
        insert.run();
    }

public:
    EvolutionSlice(SliceOptions options, const char* top, grh_runtime::RuntimeOptions& config,
                std::string_view metadata, std::string_view dag, std::string_view assignment)
        : options_(std::move(options)) {
        const auto& opt = options_;
        auto dir = opt.directory;
        output_ = opt.output;
        if (!output_.empty()) {
            if (!output_.string().ends_with(suffix))
                throw std::invalid_argument("profile output must end in " + std::string(suffix));
            if (fs::exists(output_)) throw std::runtime_error("refusing to overwrite " + output_.string());
            dir = output_.parent_path();
        }
        if (dir.empty()) dir = fs::read_symlink("/proc/self/exe").parent_path();
        fs::create_directories(dir);
        std::string temporary = (dir / ".grhsim-evolution-XXXXXX").string();
        if (!::mkdtemp(temporary.data()))
            throw std::system_error(errno, std::generic_category(), "cannot create profile in " + dir.string());
        stage_.path = temporary;
        if (output_.empty())
            output_ = dir / (std::string(top) + "-" + temporary.substr(temporary.size() - 6) + std::string(suffix));
        length = opt.length;
        startEval = opt.start;
        blockLength = opt.window;
        blockStride = opt.stride;
        db_ = std::make_unique<SliceDatabase>(stage_.path / "pending.db");
        db_->exec(R"sql(
            PRAGMA journal_mode=OFF;
            BEGIN;
            CREATE TABLE manifest(kind TEXT,version INTEGER,target TEXT,metadata TEXT,host_cpu TEXT);
            CREATE TABLE sampling(start_eval INTEGER,length_evals INTEGER,window_evals INTEGER,
                                  stride_evals INTEGER,end_eval_exclusive INTEGER,sampled_evals INTEGER);
            CREATE TABLE symbol(idx INTEGER PRIMARY KEY,kind TEXT,name TEXT,width_bits INTEGER,
                                leaves INTEGER,leaf_bytes INTEGER,is_array INTEGER);
            CREATE TABLE stat(idx INTEGER PRIMARY KEY,mode TEXT,valid INTEGER,toggle INTEGER,nz INTEGER);
            CREATE TABLE replay_window(seq INTEGER PRIMARY KEY,start_eval INTEGER,evals INTEGER,payload BLOB);
            CREATE TABLE attachment(name TEXT PRIMARY KEY,content TEXT);
            CREATE VIEW overview AS SELECT kind,version,target,host_cpu,
                json_extract(metadata,'$.revision') AS revision,
                json_extract(metadata,'$.firrtl.rtl') AS rtl_sha256,sampling.*,
                (SELECT count(*) FROM stat) AS states,(SELECT count(*) FROM replay_window) AS windows,
                EXISTS(SELECT 1 FROM attachment WHERE name='timing') AS has_timing
                FROM manifest CROSS JOIN sampling;
            CREATE VIEW state_activity AS SELECT name,width_bits,leaves,mode,valid AS sampled_evals,
                toggle AS toggle_evals,nz AS nonzero_evals,1.0*toggle/nullif(valid,0) AS toggle_rate,
                1.0*nz/nullif(valid,0) AS nonzero_rate FROM symbol JOIN stat USING(idx);
            CREATE VIEW task_cost AS SELECT json_extract(t.value,'$.island') AS island,
                json_extract(t.value,'$.task') AS task,json_extract(t.value,'$.sampled_calls') AS calls,
                json_extract(t.value,'$.compute_ticks') AS ticks,
                1.0*json_extract(t.value,'$.compute_ticks')/nullif(json_extract(t.value,'$.sampled_calls'),0)
                AS ticks_per_call FROM attachment a,json_each(a.content,'$.tasks') t WHERE a.name='timing';
        )sql");
        SliceDatabase::Insert info(*db_, "INSERT INTO manifest VALUES('evolution-slice',1,?,?,?)");
        info.text(1, top);
        info.text(2, metadata);
        const auto cpu = evolutionHost();
        info.text(3, cpu);
        info.run();
        if (!dag.empty()) {
            attachment("dag", dag);
            attachment("assignment", assignment);
            config.schedule.taskPath = (stage_.path / "tasks.json").string();
            config.schedule.taskSample = &sampling;
            separateTiming = blockStride >= blockLength + 2 * timingWarmup && length >= blockStride;
            config.schedule.taskStride = separateTiming ? 16u : 1u;
            config.schedule.taskWarmup = config.schedule.taskWindow = 0;
            if (separateTiming) {
                SliceDatabase::Insert policy(*db_, R"sql(
                    UPDATE manifest SET metadata=json_set(metadata,
                        '$.timing_gap_warmup_evals', ?, '$.timing_stride_calls', ?)
                )sql");
                policy.number(1, timingWarmup);
                policy.number(2, config.schedule.taskStride);
                policy.run();
            }
        }
        blocks_ = std::make_unique<SliceDatabase::Insert>(*db_, "INSERT INTO replay_window VALUES(?,?,?,?)");
    }

    void append(std::uint32_t sequence, std::uint64_t start, std::size_t phases, std::string_view payload) override {
        blocks_->number(1, sequence);
        blocks_->number(2, start);
        blocks_->number(3, phases);
        blocks_->blob(4, payload);
        blocks_->run();
    }

    void finish(std::span<const InputDesc> inputs, std::span<const StateDesc> states,
                std::span<const std::uint8_t> modes, std::span<const std::uint32_t> toggles,
                std::span<const std::uint32_t> nonzero, std::uint32_t phases, std::uint64_t end) override {
        blocks_.reset();
        SliceDatabase::Insert sample(*db_, "INSERT INTO sampling VALUES(?,?,?,?,?,?)");
        sample.number(1, options_.start);
        sample.number(2, options_.length);
        sample.number(3, options_.window);
        sample.number(4, options_.stride);
        sample.number(5, end);
        sample.number(6, phases);
        sample.run();
        SliceDatabase::Insert symbol(*db_, "INSERT INTO symbol VALUES(?,?,?,?,?,?,?)");
        SliceDatabase::Insert stat(*db_, "INSERT INTO stat VALUES(?,?,?,?,?)");
        std::size_t idx = 0;
        auto add = [&](const char* kind, const char* name, unsigned width, unsigned leaves,
                       unsigned bytes, unsigned array) {
            symbol.number(1, idx++);
            symbol.text(2, kind);
            symbol.text(3, name);
            symbol.number(4, width);
            symbol.number(5, leaves);
            symbol.number(6, bytes);
            symbol.number(7, array);
            symbol.run();
        };
        for (const auto& input : inputs) add("input", input.name, input.width, 1, 0, 0);
        for (std::size_t i = 0; i < states.size(); ++i) {
            const auto& st = states[i];
            stat.number(1, idx);
            add("state", st.name, st.width, st.leafCount, st.leafBytes, st.isArray);
            stat.text(2, modes[i] == 1 ? "window" : modes[i] == 2 ? "hash" : "missing");
            stat.number(3, modes[i] ? phases : 0);
            stat.number(4, toggles[i]);
            stat.number(5, nonzero[i]);
            stat.run();
        }
        ready_ = true;
    }

    void publish() override {
        if (!ready_) {
            std::fprintf(stderr, "grhsim: no evaluations in profile interval, no slice written\n");
            return;
        }
        for (const auto& file : fs::directory_iterator(stage_.path)) {
            auto name = file.path().filename().string();
            if (name != "tasks.json" && !name.starts_with("tasks.json.mode")) continue;
            std::ifstream stream(file.path());
            std::string data((std::istreambuf_iterator<char>(stream)), {});
            if (stream.bad() || data.empty()) throw std::runtime_error("cannot read task timing");
            attachment(name == "tasks.json" ? "timing" : "timing" + name.substr(10), data);
        }
        db_->exec(R"sql(
            DELETE FROM attachment WHERE name LIKE 'timing%' AND
                json_extract(content,'$.mode') != (SELECT json_extract(content,'$.mode') FROM attachment WHERE name='dag');
            UPDATE attachment SET name='timing' WHERE name LIKE 'timing.%';
            COMMIT;
        )sql");
        db_.reset();
        fs::permissions(stage_.path / "pending.db", fs::perms::owner_read | fs::perms::owner_write);
        fs::create_hard_link(stage_.path / "pending.db", output_);
        std::fprintf(stderr, "grhsim: wrote %s\n", output_.c_str());
    }
};
} // namespace
)grhslice";

} // namespace wolvrix::lib::transform::emit
