#include "core/load.hpp"
#include "core/detail/json_attributes.hpp"
#include "core/op_definition.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace wolvrix::lib::core
{

    namespace
    {

        using TimingClock = std::chrono::steady_clock;

        bool jsonSpace(unsigned char c)
        {
            // Avoid a locale lookup for ordinary structural and token bytes.
            return c == ' ' || (c >= '\t' && c <= '\r') || (c >= 0x80 && std::isspace(c));
        }

        bool jsonTimingEnabled()
        {
            static const bool enabled = []() {
                const char *env = std::getenv("WOLVRIX_JSON_TIMING");
                if (!env || *env == '\0')
                {
                    return false;
                }
                return !(env[0] == '0' && env[1] == '\0');
            }();
            return enabled;
        }

        std::size_t jsonTimingStep()
        {
            static const std::size_t step = []() {
                const char *env = std::getenv("WOLVRIX_JSON_TIMING_STEP");
                if (!env || *env == '\0')
                {
                    return static_cast<std::size_t>(1000000);
                }
                char *end = nullptr;
                const unsigned long long value = std::strtoull(env, &end, 10);
                if (end == env || *end != '\0')
                {
                    return static_cast<std::size_t>(1000000);
                }
                return static_cast<std::size_t>(value);
            }();
            return step;
        }

        double toMillis(TimingClock::duration duration)
        {
            return std::chrono::duration<double, std::milli>(duration).count();
        }

        void logJsonTiming(std::string_view label, double ms, std::string_view details = {})
        {
            std::ostringstream oss;
            oss.setf(std::ios::fixed);
            oss << std::setprecision(3);
            oss << "[wolvrix-json] " << label << " " << ms << "ms";
            if (!details.empty())
            {
                oss << " " << details;
            }
            std::cerr << oss.str() << '\n';
        }

        enum class AttributeKind
        {
            Bool,
            Int,
            Double,
            String,
            BoolArray,
            IntArray,
            DoubleArray,
            StringArray
        };

        struct JsonValue;
        class JsonFileInput;

        struct JsonArray
        {
            class Iterator;
            std::vector<JsonValue> entries;
            std::shared_ptr<JsonFileInput> file;
            uint64_t offset = 0;
            std::size_t count = 0;

            std::size_t size() const;
            void push_back(JsonValue entry);
            Iterator begin() const;
            Iterator end() const;
        };

        struct JsonValue
        {
            using Array = JsonArray;
            // Fields such as "id" and "op" repeat millions of times. Most
            // unsuccessful probes differ in the first byte. Preserve bytewise
            // lexicographic order, including empty keys and embedded NULs.
            struct FieldLess {
                using is_transparent = void;
                bool operator()(std::string_view a, std::string_view b) const noexcept {
                    if (a.empty() || b.empty()) return a.size() < b.size();
                    if (a.front() != b.front())
                        return static_cast<unsigned char>(a.front()) < static_cast<unsigned char>(b.front());
                    return a.substr(1) < b.substr(1);
                }
            };
            using Object = std::map<std::string, JsonValue, FieldLess>;

            std::variant<std::nullptr_t, bool, int64_t, double, std::string, Array, Object> value;

            bool isNull() const { return std::holds_alternative<std::nullptr_t>(value); }
            bool isBool() const { return std::holds_alternative<bool>(value); }
            bool isInt() const { return std::holds_alternative<int64_t>(value); }
            bool isDouble() const { return std::holds_alternative<double>(value); }
            bool isString() const { return std::holds_alternative<std::string>(value); }
            bool isArray() const { return std::holds_alternative<Array>(value); }
            bool isObject() const { return std::holds_alternative<Object>(value); }

            bool asBool(std::string_view ctx) const
            {
                if (!isBool())
                {
                    throw std::runtime_error(std::string(ctx) + ": expected bool");
                }
                return std::get<bool>(value);
            }

            int64_t asInt(std::string_view ctx) const
            {
                if (isInt())
                {
                    return std::get<int64_t>(value);
                }
                if (isDouble())
                {
                    double v = std::get<double>(value);
                    if (std::trunc(v) != v)
                    {
                        throw std::runtime_error(std::string(ctx) + ": expected integer number");
                    }
                    return static_cast<int64_t>(v);
                }
                throw std::runtime_error(std::string(ctx) + ": expected integer");
            }

            double asDouble(std::string_view ctx) const
            {
                if (isDouble())
                {
                    return std::get<double>(value);
                }
                if (isInt())
                {
                    return static_cast<double>(std::get<int64_t>(value));
                }
                throw std::runtime_error(std::string(ctx) + ": expected number");
            }

            const std::string &asString(std::string_view ctx) const
            {
                if (!isString())
                {
                    throw std::runtime_error(std::string(ctx) + ": expected string");
                }
                return std::get<std::string>(value);
            }

            const Array &asArray(std::string_view ctx) const
            {
                if (!isArray())
                {
                    throw std::runtime_error(std::string(ctx) + ": expected array");
                }
                return std::get<Array>(value);
            }

            const Object &asObject(std::string_view ctx) const
            {
                if (!isObject())
                {
                    throw std::runtime_error(std::string(ctx) + ": expected object");
                }
                return std::get<Object>(value);
            }
        };

        void JsonArray::push_back(JsonValue entry)
        {
            entries.push_back(std::move(entry));
        }

        std::size_t JsonArray::size() const { return file ? count : entries.size(); }

        class JsonParser
        {
        public:
            explicit JsonParser(std::string_view text) : text_(text), current_(text_.data()), end_(text_.data() + text_.size()) {}

            JsonValue parse()
            {
                skipWhitespace();
                JsonValue value = parseValue();
                skipWhitespace();
                if (current_ != end_)
                {
                    throw std::runtime_error("Trailing characters after JSON document");
                }
                return value;
            }

        private:
            JsonValue parseValue()
            {
                if (current_ == end_)
                {
                    throw std::runtime_error("Unexpected end of JSON input");
                }

                switch (*current_)
                {
                case '{':
                    return parseObject();
                case '[':
                    return parseArray();
                case '"':
                    return JsonValue{parseString()};
                case 't':
                    return JsonValue{parseLiteral("true", true)};
                case 'f':
                    return JsonValue{parseLiteral("false", false)};
                case 'n':
                    parseLiteral("null");
                    return JsonValue{std::nullptr_t{}};
                default:
                    if (*current_ == '-' || std::isdigit(static_cast<unsigned char>(*current_)))
                    {
                        return parseNumber();
                    }
                    break;
                }

                throw std::runtime_error("Invalid JSON value");
            }

            JsonValue parseObject()
            {
                JsonValue::Object obj;
                expect('{');
                skipWhitespace();
                if (consume('}'))
                {
                    return JsonValue{std::move(obj)};
                }

                while (true)
                {
                    skipWhitespace();
                    std::string key = parseString();
                    skipWhitespace();
                    expect(':');
                    skipWhitespace();
                    obj.emplace(std::move(key), parseValue());
                    skipWhitespace();
                    if (consume('}'))
                    {
                        break;
                    }
                    expect(',');
                }

                return JsonValue{std::move(obj)};
            }

            JsonValue parseArray()
            {
                JsonValue::Array arr;
                expect('[');
                skipWhitespace();
                if (consume(']'))
                {
                    return JsonValue{std::move(arr)};
                }

                while (true)
                {
                    skipWhitespace();
                    arr.push_back(parseValue());
                    skipWhitespace();
                    if (consume(']'))
                    {
                        break;
                    }
                    expect(',');
                }

                return JsonValue{std::move(arr)};
            }

            JsonValue parseNumber()
            {
                const char *start = current_;
                if (*current_ == '-')
                {
                    ++current_;
                }
                if (current_ == end_)
                {
                    throw std::runtime_error("Invalid JSON number");
                }
                if (*current_ == '0')
                {
                    ++current_;
                }
                else
                {
                    if (!std::isdigit(static_cast<unsigned char>(*current_)))
                    {
                        throw std::runtime_error("Invalid JSON number");
                    }
                    while (current_ != end_ && std::isdigit(static_cast<unsigned char>(*current_)))
                    {
                        ++current_;
                    }
                }

                bool isFloat = false;
                if (current_ != end_ && *current_ == '.')
                {
                    isFloat = true;
                    ++current_;
                    if (current_ == end_ || !std::isdigit(static_cast<unsigned char>(*current_)))
                    {
                        throw std::runtime_error("Invalid JSON number");
                    }
                    while (current_ != end_ && std::isdigit(static_cast<unsigned char>(*current_)))
                    {
                        ++current_;
                    }
                }

                if (current_ != end_ && (*current_ == 'e' || *current_ == 'E'))
                {
                    isFloat = true;
                    ++current_;
                    if (current_ != end_ && (*current_ == '+' || *current_ == '-'))
                    {
                        ++current_;
                    }
                    if (current_ == end_ || !std::isdigit(static_cast<unsigned char>(*current_)))
                    {
                        throw std::runtime_error("Invalid JSON number");
                    }
                    while (current_ != end_ && std::isdigit(static_cast<unsigned char>(*current_)))
                    {
                        ++current_;
                    }
                }

                std::string_view numberView(start, static_cast<std::size_t>(current_ - start));
                if (isFloat)
                {
                    double value = 0.0;
                    auto [ptr, ec] = std::from_chars(numberView.data(), numberView.data() + numberView.size(), value);
                    if (ec != std::errc())
                    {
                        value = std::stod(std::string(numberView));
                    }
                    return JsonValue{value};
                }

                int64_t intValue = 0;
                auto [ptr, ec] = std::from_chars(numberView.data(), numberView.data() + numberView.size(), intValue);
                if (ec != std::errc())
                {
                    intValue = std::stoll(std::string(numberView));
                }
                return JsonValue{intValue};
            }

            std::string parseString()
            {
                expect('"');
                const char *segmentStart = current_;
                while (current_ != end_)
                {
                    const char ch = *current_;
                    if (ch == '"')
                    {
                        std::string result(segmentStart, static_cast<std::size_t>(current_ - segmentStart));
                        ++current_;
                        return result;
                    }
                    if (ch == '\\')
                    {
                        break;
                    }
                    if (static_cast<unsigned char>(ch) < 0x20)
                    {
                        throw std::runtime_error("Invalid control character in string");
                    }
                    ++current_;
                }

                std::string result;
                result.reserve(static_cast<std::size_t>(current_ - segmentStart) + 8);
                result.append(segmentStart, static_cast<std::size_t>(current_ - segmentStart));
                while (current_ != end_)
                {
                    char ch = *current_++;
                    if (ch == '"')
                    {
                        return result;
                    }
                    if (ch == '\\')
                    {
                        if (current_ == end_)
                        {
                            throw std::runtime_error("Invalid escape sequence");
                        }

                        char esc = *current_++;
                        switch (esc)
                        {
                        case '"':
                        case '\\':
                        case '/':
                            result.push_back(esc);
                            break;
                        case 'b':
                            result.push_back('\b');
                            break;
                        case 'f':
                            result.push_back('\f');
                            break;
                        case 'n':
                            result.push_back('\n');
                            break;
                        case 'r':
                            result.push_back('\r');
                            break;
                        case 't':
                            result.push_back('\t');
                            break;
                        case 'u':
                        {
                            if (end_ - current_ < 4)
                            {
                                throw std::runtime_error("Invalid unicode escape");
                            }
                            unsigned value = 0;
                            for (int i = 0; i < 4; ++i)
                            {
                                char hex = *current_++;
                                value <<= 4;
                                if (hex >= '0' && hex <= '9')
                                {
                                    value |= static_cast<unsigned>(hex - '0');
                                }
                                else if (hex >= 'a' && hex <= 'f')
                                {
                                    value |= static_cast<unsigned>(hex - 'a' + 10);
                                }
                                else if (hex >= 'A' && hex <= 'F')
                                {
                                    value |= static_cast<unsigned>(hex - 'A' + 10);
                                }
                                else
                                {
                                    throw std::runtime_error("Invalid unicode escape");
                                }
                            }
                            if (value <= 0x7F)
                            {
                                result.push_back(static_cast<char>(value));
                            }
                            else if (value <= 0x7FF)
                            {
                                result.push_back(static_cast<char>(0xC0 | ((value >> 6) & 0x1F)));
                                result.push_back(static_cast<char>(0x80 | (value & 0x3F)));
                            }
                            else
                            {
                                result.push_back(static_cast<char>(0xE0 | ((value >> 12) & 0x0F)));
                                result.push_back(static_cast<char>(0x80 | ((value >> 6) & 0x3F)));
                                result.push_back(static_cast<char>(0x80 | (value & 0x3F)));
                            }
                            break;
                        }
                        default:
                            throw std::runtime_error("Invalid escape sequence");
                        }
                    }
                    else
                    {
                        if (static_cast<unsigned char>(ch) < 0x20)
                        {
                            throw std::runtime_error("Invalid control character in string");
                        }
                        result.push_back(ch);
                    }
                }
                throw std::runtime_error("Unterminated JSON string");
            }

            JsonValue parseLiteral(std::string_view literal, bool value)
            {
                for (char expected : literal)
                {
                    if (current_ == end_ || *current_++ != expected)
                    {
                        throw std::runtime_error("Invalid JSON literal");
                    }
                }
                return JsonValue{value};
            }

            void parseLiteral(std::string_view literal)
            {
                for (char expected : literal)
                {
                    if (current_ == end_ || *current_++ != expected)
                    {
                        throw std::runtime_error("Invalid JSON literal");
                    }
                }
            }

            void skipWhitespace()
            {
                while (current_ != end_ && jsonSpace(static_cast<unsigned char>(*current_)))
                {
                    ++current_;
                }
            }

            bool consume(char ch)
            {
                if (current_ != end_ && *current_ == ch)
                {
                    ++current_;
                    return true;
                }
                return false;
            }

            void expect(char ch)
            {
                if (current_ == end_ || *current_ != ch)
                {
                    throw std::runtime_error("Unexpected character in JSON stream");
                }
                ++current_;
            }

            std::string_view text_;
            const char *current_;
            const char *end_;
        };

        JsonValue parseJson(std::string_view json)
        {
            JsonParser parser(json);
            return parser.parse();
        }

        class JsonFileInput
        {
        public:
            explicit JsonFileInput(const std::filesystem::path &path) : stream_(path, std::ios::binary)
            {
                if (!stream_) throw std::runtime_error("Failed to open JSON file: " + path.string());
                stream_.seekg(0, std::ios::end);
                const auto end = stream_.tellg();
                if (end < 0) throw std::runtime_error("Failed to determine JSON file size: " + path.string());
                size_ = static_cast<uint64_t>(end);
            }

            // The cursor and end pointer refer to this object's own buffer.
            JsonFileInput(JsonFileInput&&) = delete;
            JsonFileInput& operator=(JsonFileInput&&) = delete;

            uint64_t size() const { return size_; }
            uint64_t position() const { return bufferOffset_ + (cursor_ - buffer_.data()); }

            // The outer array scan already validated nested arrays. Keep the
            // large intervals so loading a graph does not rescan all its ops.
            struct Interval {
                uint64_t end;
                std::size_t count;
            };
            std::unordered_map<uint64_t, Interval> arrays;

            void seek(uint64_t offset)
            {
                if (offset > size_) throw std::runtime_error("JSON file offset exceeds file size");
                if (offset - bufferOffset_ <= static_cast<uint64_t>(end_ - buffer_.data())) {
                    cursor_ = buffer_.data() + (offset - bufferOffset_);
                } else {
                    bufferOffset_ = offset;
                    cursor_ = end_ = buffer_.data();
                }
            }

            int peek()
            {
                if (cursor_ == end_ && !refill()) return -1;
                return static_cast<unsigned char>(*cursor_);
            }

            bool consume(char ch)
            {
                if (peek() != ch) return false;
                ++cursor_;
                return true;
            }

            // Consume an ordinary string fragment without copying it during
            // lazy array scans. The view lives only until the next refill.
            std::string_view stringFragment()
            {
                if (cursor_ == end_ && !refill()) return {};
                const auto* begin = cursor_;
                const auto* end = end_;
                auto* p = begin;
                while (p != end && *p != '"' && *p != '\\' && static_cast<unsigned char>(*p) >= 0x20) ++p;
                const auto size = static_cast<std::size_t>(p - begin);
                cursor_ = p;
                return {begin, size};
            }

            int take()
            {
                const int value = peek();
                if (value != -1) ++cursor_;
                return value;
            }

            // Borrow unescaped field names until the next read. Fall back to
            // the full decoder on an escape, control byte or split token.
            std::optional<std::string_view> plainKey() {
                if (peek() != '"') return std::nullopt;
                const auto* first = cursor_ + 1;
                const auto* end = end_;
                for (const auto* p = first; p != end; ++p) {
                    if (*p == '"') {
                        cursor_ = p + 1;
                        return std::string_view(first, p);
                    }
                    if (*p == '\\' || static_cast<unsigned char>(*p) < 0x20) break;
                }
                return std::nullopt;
            }

            // Leave split, long and non-integral tokens for the full parser.
            // parseValue has already checked the first character with peek().
            bool shortInteger(int64_t& value) {
                const auto* first = cursor_;
                const auto* end = end_;
                const bool negative = *first == '-';
                const auto* start = first + negative;
                const auto* p = start;
                value = 0;
                while (p != end && *p >= '0' && *p <= '9') {
                    if (p - start == 18) return false;
                    value = value * 10 + (*p++ - '0');
                }
                if (p == start || p == end || (p - start > 1 && *start == '0') ||
                    *p == '.' || *p == 'E' || *p == 'e') return false;
                cursor_ = p;
                if (negative) value = -value;
                return true;
            }

            void skipWhitespace() {
                for (;;) {
                    while (cursor_ != end_ && jsonSpace(static_cast<unsigned char>(*cursor_))) ++cursor_;
                    if (cursor_ != end_ || !refill()) return;
                }
            }

        private:
            bool refill()
            {
                const auto offset = position();
                if (offset == size_) return false;
                stream_.clear();
                stream_.seekg(static_cast<std::streamoff>(offset));
                const auto length = static_cast<std::streamsize>(
                    std::min<uint64_t>(buffer_.size(), size_ - offset));
                stream_.read(buffer_.data(), length);
                if (stream_.gcount() != length)
                    throw std::runtime_error("Failed to read JSON file");
                bufferOffset_ = offset;
                cursor_ = buffer_.data();
                end_ = cursor_ + length;
                return true;
            }

            std::ifstream stream_;
            std::array<char, 64 * 1024> buffer_{};
            uint64_t size_ = 0;
            const char* cursor_ = buffer_.data();
            uint64_t bufferOffset_ = 0;
            const char* end_ = buffer_.data();
        };

        // Arrays retain only a file interval and element count. Their iterators
        // materialize one record, including nested lazy arrays, at a time.
        class JsonFileParser
        {
        public:
            explicit JsonFileParser(const std::shared_ptr<JsonFileInput>& file) : file_(file) {}

            JsonValue parse()
            {
                file_->seek(0);
                skipWhitespace();
                auto result = parseValue<true>();
                skipWhitespace();
                if (file_->peek() != -1)
                    throw std::runtime_error("Trailing characters after JSON document");
                return result;
            }

            JsonValue parseElement(uint64_t offset)
            {
                file_->seek(offset);
                skipWhitespace();
                return parseValue<true>();
            }

            template<typename Field>
            void parseRecord(uint64_t offset, std::string_view context, Field field) {
                file_->seek(offset);
                skipWhitespace();
                if (file_->peek() != '{') throw std::runtime_error(std::string(context) + ": expected object");
                parseFields<true>(field);
            }

            uint64_t nextElement(uint64_t offset)
            {
                file_->seek(offset);
                skipWhitespace();
                expect(',');
                skipWhitespace();
                return file_->position();
            }

        private:
            // The validation pass only needs the token boundaries. In
            // particular, don't construct a variant for every skipped field.
            template<bool materialize>
            using Parsed = std::conditional_t<materialize, JsonValue, std::nullptr_t>;

            template<bool materialize>
            Parsed<materialize> parseValue()
            {
                switch (file_->peek())
                {
                case '{': return parseObject<materialize>();
                case '[': return parseArray<materialize>();
                case '"': return parseString<materialize>();
                case 't': return parseLiteral<materialize>("true", true);
                case 'f': return parseLiteral<materialize>("false", false);
                case 'n': return parseLiteral<materialize>("null", nullptr);
                case -1: throw std::runtime_error("Unexpected end of JSON input");
                default:
                    if (file_->peek() == '-' || digit(file_->peek())) return parseNumber<materialize>();
                    throw std::runtime_error("Invalid JSON value");
                }
            }

            template<bool materialize>
            Parsed<materialize> parseObject()
            {
                JsonValue::Object object;
                parseFields<materialize>([&](std::string_view key) {
                    const auto [it, first] = object.try_emplace(std::string(key));
                    return first ? &it->second : nullptr;
                });
                if constexpr (materialize) return JsonValue{std::move(object)};
                else return nullptr;
            }

            template<bool materialize, typename Field>
            void parseFields(Field field) {
                expect('{');
                skipWhitespace();
                if (consume('}')) return;
                while (true)
                {
                    skipWhitespace();
                    JsonValue* destination = nullptr;
                    if (const auto key = file_->plainKey()) {
                        if constexpr (materialize) destination = field(*key);
                    } else if constexpr (materialize) {
                        destination = field(std::get<std::string>(parseString<true>().value));
                    } else {
                        parseString<false>();
                    }
                    skipWhitespace();
                    expect(':');
                    skipWhitespace();
                    auto value = parseValue<materialize>();
                    if constexpr (materialize)
                        if (destination) *destination = std::move(value);
                    skipWhitespace();
                    if (consume('}')) break;
                    expect(',');
                }
            }

            template<bool materialize>
            Parsed<materialize> parseArray()
            {
                expect('[');
                skipWhitespace();
                JsonArray array;
                array.offset = file_->position();
                if constexpr (materialize) {
                    array.file = file_;
                    if (const auto it = file_->arrays.find(array.offset); it != file_->arrays.end()) {
                        file_->seek(it->second.end);
                        array.count = it->second.count;
                        return JsonValue{std::move(array)};
                    }
                }
                if (!consume(']'))
                {
                    while (true)
                    {
                        parseValue<false>();
                        ++array.count;
                        skipWhitespace();
                        if (consume(']')) break;
                        expect(',');
                        skipWhitespace();
                    }
                }
                if (!materialize && file_->position() - array.offset >= 4096)
                    file_->arrays.emplace(array.offset, JsonFileInput::Interval{file_->position(), array.count});
                if constexpr (materialize) return JsonValue{std::move(array)};
                else return nullptr;
            }

            template<bool materialize>
            Parsed<materialize> parseString()
            {
                expect('"');
                std::string token;
                bool needsDecoding = false;
                while (true)
                {
                    const auto fragment = file_->stringFragment();
                    if constexpr (materialize) token.append(fragment);
                    const int value = file_->take();
                    if (value == -1) throw std::runtime_error("Unterminated JSON string");
                    const char ch = static_cast<char>(value);
                    if (ch == '"') break;
                    if (value < 0x20) throw std::runtime_error("Invalid control character in string");
                    if constexpr (materialize) token.push_back(ch);
                    if (ch != '\\') continue;
                    needsDecoding = true;
                    const int escaped = file_->take();
                    if (escaped == -1) throw std::runtime_error("Invalid escape sequence");
                    if constexpr (materialize) token.push_back(static_cast<char>(escaped));
                    switch (escaped)
                    {
                    case '"': case '\\': case '/': case 'b': case 'f': case 'n': case 'r': case 't': break;
                    case 'u':
                        for (unsigned i = 0; i < 4; ++i)
                        {
                            const int hex = file_->take();
                            if (!digit(hex) && !(hex >= 'a' && hex <= 'f') && !(hex >= 'A' && hex <= 'F'))
                                throw std::runtime_error("Invalid unicode escape");
                            if constexpr (materialize) token.push_back(static_cast<char>(hex));
                        }
                        break;
                    default: throw std::runtime_error("Invalid escape sequence");
                    }
                }
                // Reuse the text parser's Unicode and escape representation.
                if constexpr (materialize) {
                    if (!needsDecoding) return JsonValue{std::move(token)};
                    return parseJson('"' + token + '"');
                } else return nullptr;
            }

            template<bool materialize>
            Parsed<materialize> parseNumber()
            {
                int64_t small;
                if (file_->shortInteger(small)) {
                    if constexpr (materialize) return JsonValue{small};
                    else return nullptr;
                }
                std::string token;
                bool integral = true;
                const auto append = [&] { token.push_back(static_cast<char>(file_->take())); };
                if (file_->peek() == '-') append();
                if (file_->peek() == '0') append();
                else
                {
                    if (!digit(file_->peek())) throw std::runtime_error("Invalid JSON number");
                    while (digit(file_->peek())) append();
                }
                if (file_->peek() == '.')
                {
                    integral = false;
                    append();
                    if (!digit(file_->peek())) throw std::runtime_error("Invalid JSON number");
                    while (digit(file_->peek())) append();
                }
                if (file_->peek() == 'e' || file_->peek() == 'E')
                {
                    integral = false;
                    append();
                    if (file_->peek() == '+' || file_->peek() == '-') append();
                    if (!digit(file_->peek())) throw std::runtime_error("Invalid JSON number");
                    while (digit(file_->peek())) append();
                }
                // Small integral tokens cannot overflow int64_t. The lexical
                // checks above are sufficient during a nonmaterializing scan.
                if (integral && token.size() <= 18) {
                    if constexpr (materialize) {
                        int64_t value = 0;
                        std::from_chars(token.data(), token.data() + token.size(), value);
                        return JsonValue{value};
                    } else return nullptr;
                }
                if constexpr (materialize) return parseJson(token);
                else {
                    parseJson(token);
                    return nullptr;
                }
            }

            template<bool materialize, typename T>
            Parsed<materialize> parseLiteral(std::string_view literal, T value)
            {
                for (const char expected : literal)
                    if (file_->take() != expected) throw std::runtime_error("Invalid JSON literal");
                if constexpr (materialize) return JsonValue{value};
                else return nullptr;
            }

            static bool digit(int ch) { return ch >= '0' && ch <= '9'; }

            void skipWhitespace() { file_->skipWhitespace(); }

            bool consume(char ch)
            {
                return file_->consume(ch);
            }

            void expect(char ch)
            {
                if (!consume(ch)) throw std::runtime_error("Unexpected character in JSON stream");
            }

            const std::shared_ptr<JsonFileInput>& file_;
        };

        class JsonArray::Iterator
        {
        public:
            Iterator(const JsonArray &array, std::size_t index) : array_(&array), index_(index), offset_(array.offset) {}

            const JsonValue &operator*()
            {
                if (!array_->file) return array_->entries[index_];
                if (!value_)
                {
                    value_.emplace(JsonFileParser(array_->file).parseElement(offset_));
                    next_ = array_->file->position();
                }
                return *value_;
            }

            Iterator &operator++()
            {
                if (array_->file)
                {
                    if (!next_) operator*();
                    if (index_ + 1 < array_->count)
                        offset_ = JsonFileParser(array_->file).nextElement(next_);
                    next_ = 0;
                    value_.reset();
                }
                ++index_;
                return *this;
            }

            bool operator!=(const Iterator &other) const { return index_ != other.index_; }

            // Stream the two high-volume record types into caller-owned
            // fields. Keep the first duplicate and report unknown fields in
            // the same lexical order as the in-memory object parser.
            template<std::size_t N>
            auto recordFields(std::string_view context, const std::string_view (&names)[N],
                              std::array<std::optional<JsonValue>, N>& storage) {
                std::array<const JsonValue*, N> result{};
                if (!array_->file) {
                    std::size_t i = 0;
                    for (const auto& [key, value] : array_->entries[index_].asObject(context)) {
                        while (i < N && names[i] != key) ++i;
                        if (i == N) throw std::runtime_error(std::string(context) + ": unknown field " + key);
                        result[i++] = &value;
                    }
                    return result;
                }
                std::optional<std::string> unknown;
                JsonFileParser(array_->file).parseRecord(offset_, context, [&](std::string_view key) -> JsonValue* {
                    for (std::size_t i = 0; i < N; ++i) {
                        if (names[i].size() != key.size() || names[i].front() != key.front() || names[i] != key)
                            continue;
                        if (result[i]) return nullptr;
                        auto& value = storage[i].emplace();
                        result[i] = &value;
                        return &value;
                    }
                    if (!unknown || key < *unknown) unknown = key;
                    return nullptr;
                });
                next_ = array_->file->position();
                if (unknown) throw std::runtime_error(std::string(context) + ": unknown field " + *unknown);
                return result;
            }

        private:
            const JsonArray *array_;
            std::size_t index_;
            uint64_t offset_;
            uint64_t next_ = 0;
            std::optional<JsonValue> value_;
        };

        JsonArray::Iterator JsonArray::begin() const { return Iterator(*this, 0); }
        JsonArray::Iterator JsonArray::end() const { return Iterator(*this, size()); }

        AttributeKind parseAttributeKind(std::string_view text)
        {
            if (text == "bool")
            {
                return AttributeKind::Bool;
            }
            if (text == "int")
            {
                return AttributeKind::Int;
            }
            if (text == "double")
            {
                return AttributeKind::Double;
            }
            if (text == "string")
            {
                return AttributeKind::String;
            }
            if (text == "bool[]")
            {
                return AttributeKind::BoolArray;
            }
            if (text == "int[]")
            {
                return AttributeKind::IntArray;
            }
            if (text == "double[]")
            {
                return AttributeKind::DoubleArray;
            }
            if (text == "string[]")
            {
                return AttributeKind::StringArray;
            }
            throw std::runtime_error("Unknown attribute kind: " + std::string(text));
        }

        AttributeValue parseAttributeValue(const JsonValue &jsonAttr)
        {
            const auto &object = jsonAttr.asObject("attribute");
            const auto kindIt = object.find("t");
            if (kindIt == object.end()) throw std::runtime_error("Attribute object missing t");
            const AttributeKind kind = parseAttributeKind(kindIt->second.asString("attribute.t"));
            const auto valueIt = object.find("v");
            const auto valuesIt = object.find("vs");

            auto validateAndReturn = [](AttributeValue attr) -> AttributeValue
            {
                if (!detail::attributeValueIsJsonSerializable(attr))
                {
                    throw std::runtime_error("Attribute value is not JSON serializable");
                }
                return attr;
            };

            switch (kind)
            {
            case AttributeKind::Bool:
                if (valueIt == object.end())
                {
                    throw std::runtime_error("Bool attribute missing value");
                }
                return validateAndReturn(AttributeValue{valueIt->second.asBool("attribute.v")});
            case AttributeKind::Int:
                if (valueIt == object.end())
                {
                    throw std::runtime_error("Int attribute missing value");
                }
                return validateAndReturn(AttributeValue{valueIt->second.asInt("attribute.v")});
            case AttributeKind::Double:
                if (valueIt == object.end())
                {
                    throw std::runtime_error("Double attribute missing value");
                }
                return validateAndReturn(AttributeValue{valueIt->second.asDouble("attribute.v")});
            case AttributeKind::String:
                if (valueIt == object.end())
                {
                    throw std::runtime_error("String attribute missing value");
                }
                return validateAndReturn(AttributeValue{valueIt->second.asString("attribute.v")});
            case AttributeKind::BoolArray:
            {
                if (valuesIt == object.end())
                {
                    throw std::runtime_error("Bool array attribute missing values");
                }
                std::vector<bool> arr;
                arr.reserve(valuesIt->second.asArray("attribute.vs").size());
                for (const auto &entry : valuesIt->second.asArray("attribute.vs"))
                {
                    arr.push_back(entry.asBool("attribute.vs[]"));
                }
                return validateAndReturn(AttributeValue{std::move(arr)});
            }
            case AttributeKind::IntArray:
            {
                if (valuesIt == object.end())
                {
                    throw std::runtime_error("Int array attribute missing values");
                }
                std::vector<int64_t> arr;
                arr.reserve(valuesIt->second.asArray("attribute.vs").size());
                for (const auto &entry : valuesIt->second.asArray("attribute.vs"))
                {
                    arr.push_back(entry.asInt("attribute.vs[]"));
                }
                return validateAndReturn(AttributeValue{std::move(arr)});
            }
            case AttributeKind::DoubleArray:
            {
                if (valuesIt == object.end())
                {
                    throw std::runtime_error("Double array attribute missing values");
                }
                std::vector<double> arr;
                arr.reserve(valuesIt->second.asArray("attribute.vs").size());
                for (const auto &entry : valuesIt->second.asArray("attribute.vs"))
                {
                    arr.push_back(entry.asDouble("attribute.vs[]"));
                }
                return validateAndReturn(AttributeValue{std::move(arr)});
            }
            case AttributeKind::StringArray:
            {
                if (valuesIt == object.end())
                {
                    throw std::runtime_error("String array attribute missing values");
                }
                std::vector<std::string> arr;
                arr.reserve(valuesIt->second.asArray("attribute.vs").size());
                for (const auto &entry : valuesIt->second.asArray("attribute.vs"))
                {
                    arr.push_back(entry.asString("attribute.vs[]"));
                }
                return validateAndReturn(AttributeValue{std::move(arr)});
            }
            }
            throw std::runtime_error("Unhandled attribute kind");
        }

        void checkFields(const JsonValue::Object& object, std::string_view context,
                         std::initializer_list<std::string_view> fields)
        {
            for (const auto& entry : object)
                if (std::find(fields.begin(), fields.end(), entry.first) == fields.end())
                    throw std::runtime_error(std::string(context) + ": unknown field " + entry.first);
        }

        // Recognize exact retired keys so unrelated user attributes remain loadable.
        constexpr std::string_view legacyGrhsimGraphMetadata[] = {
            "f54.decode-comparison-count",
            "f54.decode-family-count",
            "f54.fixedPointBody",
            "f54.latch-reads-normalized",
            "f54.r14.array-element.matches",
            "f54.r14.array-element.removed-operations",
            "f54.r14.concat-slice.matches",
            "f54.r14.concat-slice.removed-operations",
            "f54.r14.dead-assembly.matches",
            "f54.r14.dead-assembly.removed-operations",
            "f54.r14.field-compare.matches",
            "f54.r14.field-compare.removed-operations",
            "f54.r14.mux-slice.matches",
            "f54.r14.mux-slice.removed-operations",
            "f54.read.array-mux",
            "f54.read.constant-index",
            "f54.read.range-proof",
            "f54.stage1-imported",
            "f54.stage2.activity-driven-outputs",
            "f54.stage2.decode-families",
            "f54.stage2.duplicate-costs",
            "f54.stage2.duplicate-counts",
            "f54.stage2.epsilon",
            "f54.stage2.schedule",
            "f54.stage2.unbounded-writes",
            "f54.state.after.states",
            "f54.state.after.writes",
            "f54.state.before.states",
            "f54.state.before.writes",
            "f54.state.coalesce",
            "f54.state.duplicate",
            "f54.state.grouped-writes",
            "f54.state.groups",
            "f54.state.identity",
            "f54.state.invariant",
            "f54.state.mutually-exclusive",
            "f54.state.self-hold",
            "f54.state.unread",
            "f54.value-sources",
        };
        constexpr std::string_view legacyGrhsimOpAttrs[] = {
            "f54.decode-family",
            "f54.firrtl.provenance",
            "f54.firrtl.provenance-instance",
            "f54.firrtl.provenance-synthetic",
            "f54.firrtl.provenance-truncated",
            "f54.source",
            "f54.state.write-group",
            "f54ReadConstantIndices",
            "f54ReadInBounds",
        };

        [[noreturn]] void rejectLegacyGrhsimCheckpoint(std::string_view context, std::string_view name)
        {
            throw std::runtime_error("Incompatible GRHSIM checkpoint: legacy " + std::string(context) +
                                     " '" + std::string(name) + "'. Regenerate the checkpoint from source.");
        }

        bool isLegacyFixedPointBody(std::string_view symbol)
        {
            return symbol.starts_with("f54.fixedpoint.");
        }

        std::optional<SrcLoc> parseSrcLoc(const JsonValue &json, std::string_view context)
        {
            const auto &object = json.asObject(context);
            SrcLoc info{};

            if (auto fileIt = object.find("file"); fileIt != object.end())
            {
                info.file = fileIt->second.asString(std::string(context) + ".file");
            }

            if (auto lineIt = object.find("line"); lineIt != object.end())
            {
                info.line = static_cast<uint32_t>(lineIt->second.asInt(std::string(context) + ".line"));
            }

            if (auto colIt = object.find("col"); colIt != object.end())
            {
                info.column = static_cast<uint32_t>(colIt->second.asInt(std::string(context) + ".col"));
            }

            if (auto endLineIt = object.find("endLine"); endLineIt != object.end())
            {
                info.endLine = static_cast<uint32_t>(endLineIt->second.asInt(std::string(context) + ".endLine"));
            }

            if (auto endColIt = object.find("endCol"); endColIt != object.end())
            {
                info.endColumn = static_cast<uint32_t>(endColIt->second.asInt(std::string(context) + ".endCol"));
            }

            if (auto originIt = object.find("origin"); originIt != object.end())
            {
                info.origin = originIt->second.asString(std::string(context) + ".origin");
            }

            if (auto passIt = object.find("pass"); passIt != object.end())
            {
                info.pass = passIt->second.asString(std::string(context) + ".pass");
            }

            if (auto noteIt = object.find("note"); noteIt != object.end())
            {
                info.note = noteIt->second.asString(std::string(context) + ".note");
            }

            if (info.file.empty() && info.line == 0 && info.column == 0 &&
                info.endLine == 0 && info.endColumn == 0 &&
                info.origin.empty() && info.pass.empty() && info.note.empty())
            {
                return std::nullopt;
            }
            return info;
        }

        void parseSemanticTree(Graph &graph, const JsonValue &json)
        {
            if (graph.semanticTree()) throw std::runtime_error("Graph SemanticTree is already initialized");
            const auto &object = json.asObject("graph.semanticTree");
            for (const auto &[key, ignored] : object) {
                (void)ignored;
                if (key != "sourceUnit" && key != "circuit" && key != "rootPath" &&
                    key != "namesFlattened" && key != "nextNodeId" && key != "paths" && key != "nodes" &&
                    key != "boundaryUses")
                    throw std::runtime_error("Unknown SemanticTree field: " + key);
            }
            const auto parseId = [](const JsonValue &entry, std::string_view context, bool allowZero = false) {
                const int64_t value = entry.asInt(context);
                if (value < (allowZero ? 0 : 1) || static_cast<uint64_t>(value) > std::numeric_limits<uint32_t>::max())
                    throw std::runtime_error(std::string(context) + ": invalid uint32 ID");
                return static_cast<uint32_t>(value);
            };
            const auto root = parseId(object.at("rootPath"), "semanticTree.rootPath");
            if (root != 1) throw std::runtime_error("SemanticTree rootPath must be 1");
            struct PathRecord {
                uint32_t parent;
                std::string name;
                std::vector<uint32_t> children;
            };
            std::unordered_map<uint32_t, PathRecord> paths;
            for (const auto &entry : object.at("paths").asArray("semanticTree.paths")) {
                const auto &path = entry.asObject("semanticTree.paths[]");
                for (const auto &[key, ignored] : path) {
                    (void)ignored;
                    if (key != "id" && key != "parent" && key != "name")
                        throw std::runtime_error("Unknown SemanticTree path field: " + key);
                }
                const auto id = parseId(path.at("id"), "semanticTree.path.id");
                const auto parent = parseId(path.at("parent"), "semanticTree.path.parent", true);
                if (!paths.emplace(id, PathRecord{parent, path.at("name").asString("semanticTree.path.name"), {}}).second)
                    throw std::runtime_error("Duplicate SemanticTree Path ID");
            }
            const auto rootRecord = paths.find(root);
            if (rootRecord == paths.end() || rootRecord->second.parent != 0)
                throw std::runtime_error("SemanticTree root must be a parentless Path");
            graph.getOrCreateSemanticTree(object.at("sourceUnit").asString("semanticTree.sourceUnit"),
                                          object.at("circuit").asString("semanticTree.circuit"),
                                          rootRecord->second.name);
            for (const auto &[id, path] : paths) {
                if (id == root) continue;
                const auto parent = paths.find(path.parent);
                if (parent == paths.end()) throw std::runtime_error("SemanticTree Path has unknown parent");
                parent->second.children.push_back(id);
            }
            std::vector<uint32_t> pending{root};
            for (std::size_t index = 0; index < pending.size(); ++index) {
                const auto id = pending[index];
                const auto &path = paths.at(id);
                if (id != root) graph.semanticTree()->importPath(id, path.parent, path.name);
                pending.insert(pending.end(), path.children.begin(), path.children.end());
            }
            if (pending.size() != paths.size()) throw std::runtime_error("SemanticTree Path cycle");
            for (const auto &entry : object.at("nodes").asArray("semanticTree.nodes")) {
                const auto &node = entry.asObject("semanticTree.nodes[]");
                for (const auto &[key, ignored] : node) {
                    (void)ignored;
                    if (key != "id" && key != "parent" && key != "name" && key != "ops" && key != "anchors")
                        throw std::runtime_error("Unknown SemanticTree Node field: " + key);
                }
                const auto id = parseId(node.at("id"), "semanticTree.node.id");
                const auto parent = parseId(node.at("parent"), "semanticTree.node.parent");
                if (graph.semanticTree()->contains(id)) throw std::runtime_error("Duplicate SemanticTree Node ID");
                graph.semanticTree()->importNode(id, parent, node.at("name").asString("semanticTree.node.name"));
                (void)node.at("ops").asArray("semanticTree.node.ops");
                if (const auto anchors = node.find("anchors"); anchors != node.end())
                    (void)anchors->second.asArray("semanticTree.node.anchors");
            }
            auto& tree = *graph.semanticTree();
            tree.setNextNodeId(parseId(object.at("nextNodeId"), "semanticTree.nextNodeId"));
            tree.setNamesFlattened(object.at("namesFlattened").asBool("semanticTree.namesFlattened"));
        }

        // StoreJson numbers records from one. Bound the direct index by the
        // record count and keep arbitrary external IDs in a sparse overflow.
        template<typename Id>
        class LocalIds
        {
        public:
            explicit LocalIds(std::size_t count) : dense_(count) {}

            bool insert(uint32_t key, Id id)
            {
                if (key > dense_.size()) return sparse_.emplace(key, id).second;
                auto &slot = dense_[key - 1];
                if (slot) return false;
                slot = id;
                return true;
            }

            Id lookup(uint32_t key) const
            {
                if (key <= dense_.size()) return dense_[key - 1];
                const auto it = sparse_.find(key);
                return it == sparse_.end() ? Id{} : it->second;
            }

        private:
            std::vector<Id> dense_;
            std::unordered_map<uint32_t, Id> sparse_;
        };

    } // namespace

    template<typename Parse>
    static Design loadDesignJson(Parse &&parse, uint64_t bytes)
    {
        const bool timingEnabled = jsonTimingEnabled();
        const std::size_t progressStep = timingEnabled ? jsonTimingStep() : 0;
        TimingClock::time_point totalStart;
        if (timingEnabled)
        {
            totalStart = TimingClock::now();
        }

        TimingClock::time_point parseStart;
        if (timingEnabled)
        {
            parseStart = TimingClock::now();
        }
        JsonValue root = parse();
        if (timingEnabled)
        {
            const auto parseEnd = TimingClock::now();
            std::ostringstream details;
            details << "bytes=" << bytes;
            logJsonTiming("load_json.parse", toMillis(parseEnd - parseStart), details.str());
        }
        const auto &rootObj = root.asObject("design");
        checkFields(rootObj, "design", {"graphs", "aliases", "declaredSymbols", "tops"});
        Design design;
        auto graphsIt = rootObj.find("graphs");
        if (graphsIt == rootObj.end())
        {
            throw std::runtime_error("Design JSON missing graphs field");
        }
        const auto &graphsArray = graphsIt->second.asArray("graphs");
        std::size_t totalGraphs = 0;
        std::size_t totalDeclared = 0;
        std::size_t totalValues = 0;
        std::size_t totalOps = 0;
        std::size_t totalPortsIn = 0;
        std::size_t totalPortsOut = 0;
        std::size_t totalPortsInout = 0;
        TimingClock::time_point graphsStart;
        if (timingEnabled)
        {
            graphsStart = TimingClock::now();
        }
        for (const auto &graphValue : graphsArray)
        {
            TimingClock::time_point graphStart;
            TimingClock::time_point declaredEnd;
            TimingClock::time_point valuesEnd;
            TimingClock::time_point portsEnd;
            TimingClock::time_point opsEnd;
            if (timingEnabled)
            {
                graphStart = TimingClock::now();
            }
            const auto &graphObj = graphValue.asObject("graph");
            checkFields(graphObj, "graph", {"symbol", "semanticTree", "metadata", "declaredSymbols",
                                            "generateGroups", "vals", "ports", "ops"});
            auto symbolIt = graphObj.find("symbol");
            if (symbolIt == graphObj.end())
            {
                throw std::runtime_error("Graph JSON missing symbol");
            }
            const std::string graphSymbol = symbolIt->second.asString("graph.symbol");
            if (graphSymbol.empty())
            {
                throw std::runtime_error("Graph JSON symbol is empty");
            }
            Graph &graph = design.createGraph(graphSymbol);
            if (const auto tree = graphObj.find("semanticTree"); tree != graphObj.end())
                parseSemanticTree(graph, tree->second);
            if (const auto metadata = graphObj.find("metadata"); metadata != graphObj.end())
            {
                for (const auto &[key, entry] : metadata->second.asObject("graph.metadata"))
                {
                    // Retired static-activity annotations can occur in old staged checkpoints.
                    if (key == "f54.activity-default" || key == "f54.value-activities")
                    {
                        continue;
                    }
                    if (std::ranges::binary_search(legacyGrhsimGraphMetadata, key))
                    {
                        rejectLegacyGrhsimCheckpoint("graph metadata key", key);
                    }
                    if (key == "grhsim.simplify.fixed-point-body" && isLegacyFixedPointBody(graphSymbol))
                    {
                        rejectLegacyGrhsimCheckpoint("fixed-point body symbol", graphSymbol);
                    }
                    graph.setMetadata(key, parseAttributeValue(entry));
                }
            }
            ++totalGraphs;
            if (timingEnabled)
            {
                std::ostringstream details;
                details << "symbol=" << graphSymbol;
                logJsonTiming("load_json.graph.start", 0.0, details.str());
            }

            auto declaredIt = graphObj.find("declaredSymbols");
            if (declaredIt == graphObj.end())
            {
                throw std::runtime_error("Graph JSON missing declaredSymbols");
            }
            const auto &declaredArray = declaredIt->second.asArray("graph.declaredSymbols");

            const auto valuesIt = graphObj.find("vals");
            if (valuesIt == graphObj.end())
            {
                throw std::runtime_error("Graph JSON missing vals array");
            }
            const auto &valuesArray = valuesIt->second.asArray("graph.vals");

            const auto opsIt = graphObj.find("ops");
            const JsonValue::Array *opsArray = nullptr;
            if (opsIt != graphObj.end())
            {
                opsArray = &opsIt->second.asArray("graph.ops");
            }
            const std::size_t opReserve = opsArray ? opsArray->size() : 0;

            const std::size_t symbolReserve = declaredArray.size() + valuesArray.size() + opReserve + 64;
            graph.reserveSymbolCapacity(symbolReserve);
            graph.reserveDeclaredSymbolCapacity(declaredArray.size());
            graph.reserveValueCapacity(valuesArray.size());
            graph.reserveOperationCapacity(opReserve);

            std::size_t declaredCount = 0;
            for (const auto &entry : declaredArray)
            {
                const std::string name = entry.asString("graph.declaredSymbols[]");
                if (name.empty())
                {
                    throw std::runtime_error("Graph declared symbol is empty");
                }
                SymbolId sym = graph.lookupSymbol(name);
                if (!sym.valid())
                {
                    sym = graph.internSymbol(name);
                }
                if (!sym.valid())
                {
                    throw std::runtime_error("Declared symbol is already bound to value/operation: " + name);
                }
                graph.addDeclaredSymbol(sym);
                ++declaredCount;
            }
            totalDeclared += declaredCount;
            if (timingEnabled)
            {
                declaredEnd = TimingClock::now();
            }

            // generateGroups is an optional field: JSON written before its
            // introduction omits it entirely and loads as an empty set.
            if (auto groupsIt = graphObj.find("generateGroups"); groupsIt != graphObj.end())
            {
                auto symbolByText = [&](const std::string &text,
                                        std::string_view context) -> SymbolId
                {
                    if (text.empty())
                    {
                        throw std::runtime_error(std::string(context) + " symbol is empty");
                    }
                    SymbolId sym = graph.lookupSymbol(text);
                    if (!sym.valid())
                    {
                        sym = graph.internSymbol(text);
                    }
                    if (!sym.valid())
                    {
                        throw std::runtime_error(std::string(context) +
                                                 " symbol already bound to value/operation: " + text);
                    }
                    return sym;
                };
                const auto &groupsArray = groupsIt->second.asArray("graph.generateGroups");
                for (const auto &entry : groupsArray)
                {
                    const auto &groupObj = entry.asObject("graph.generateGroups[]");
                    const auto scopeIt = groupObj.find("scope");
                    const auto nameIt = groupObj.find("name");
                    const auto symbolsIt = groupObj.find("symbols");
                    if (scopeIt == groupObj.end() || nameIt == groupObj.end() ||
                        symbolsIt == groupObj.end())
                    {
                        throw std::runtime_error("Generate group entry missing required fields");
                    }
                    const SymbolId scope = symbolByText(
                        scopeIt->second.asString("generateGroups.scope"), "Generate group scope");
                    const SymbolId groupName = symbolByText(
                        nameIt->second.asString("generateGroups.name"), "Generate group name");
                    const std::size_t groupIndex = graph.addGenerateGroup(scope, groupName);
                    for (const auto &symEntry : symbolsIt->second.asArray("generateGroups.symbols"))
                    {
                        const SymbolId member = symbolByText(
                            symEntry.asString("generateGroups.symbols[]"),
                            "Generate group member");
                        graph.addGenerateGroupSymbol(groupIndex, member);
                    }
                }
            }

            std::unordered_set<uint32_t> declaredInputs;
            std::unordered_set<uint32_t> declaredOutputs;
            std::unordered_set<uint32_t> declaredInouts;
            LocalIds<ValueId> valueIds(valuesArray.size());
            LocalIds<OperationId> operationIds(opReserve);
            bool hasDefUsers = false;
            const auto parseLocalId = [&](const JsonValue &entry, std::string_view context) -> uint32_t {
                const int64_t id = entry.asInt(context);
                if (id <= 0 || static_cast<uint64_t>(id) > std::numeric_limits<uint32_t>::max())
                    throw std::runtime_error(std::string(context) + ": expected positive 32-bit ID");
                return static_cast<uint32_t>(id);
            };
            const auto parseValueRef = [&](const JsonValue &entry, std::string_view context) -> ValueId {
                const uint32_t id = parseLocalId(entry, context);
                const auto value = valueIds.lookup(id);
                if (!value)
                    throw std::runtime_error(std::string(context) + ": unknown value ID " + std::to_string(id));
                return value;
            };
            const auto parseOperationRef = [&](const JsonValue &entry, std::string_view context) -> OperationId {
                const uint32_t id = parseLocalId(entry, context);
                const auto operation = operationIds.lookup(id);
                if (!operation)
                    throw std::runtime_error(std::string(context) + ": unknown operation ID " + std::to_string(id));
                return operation;
            };

            const std::size_t ioReserve = std::max<std::size_t>(32, valuesArray.size() / 32);
            declaredInputs.reserve(ioReserve);
            declaredOutputs.reserve(ioReserve);
            declaredInouts.reserve(ioReserve);

            std::size_t valuesCount = 0;
            TimingClock::time_point valuesStart;
            double valuesSymbolMs = 0.0;
            double valuesCreateMs = 0.0;
            double valuesLocMs = 0.0;
            std::size_t valuesLocCount = 0;
            if (timingEnabled)
            {
                valuesStart = TimingClock::now();
            }
            for (auto record = valuesArray.begin(), end = valuesArray.end(); record != end; ++record)
            {
                static constexpr std::string_view fields[] = {
                    "def", "domain", "id", "in", "inout", "loc", "out", "sgn", "shape", "sym", "type", "users", "w"};
                static_assert(std::ranges::is_sorted(fields));
                std::array<std::optional<JsonValue>, std::size(fields)> storage;
                const auto [defField, domainField, idField, inField, inoutField, dbgField, outField, signField,
                            shapeField, symField, typeField, usersField, widthField] =
                    record.recordFields("value", fields, storage);
                if (!idField || !widthField || !signField || !inField || !outField)
                {
                    throw std::runtime_error("Value entry missing required fields");
                }
                std::string symbol;
                if (symField)
                {
                    symbol = symField->asString("value.sym");
                    if (symbol.empty())
                        throw std::runtime_error("Value symbol is empty");
                }
                int64_t width = widthField->asInt("value.w");
                if (width < std::numeric_limits<int32_t>::min() || width > std::numeric_limits<int32_t>::max())
                    throw std::runtime_error("Value width exceeds int32 capacity");
                bool isSigned = signField->asBool("value.sgn");
                auto domain = LogicDomain::FourState;
                if (domainField)
                {
                    const auto parsed = parseLogicDomain(domainField->asString("value.domain"));
                    if (!parsed) throw std::runtime_error("Unknown value domain");
                    domain = *parsed;
                }
                else throw std::runtime_error("Value is missing domain");
                ValueType valueType = ValueType::Logic;
                if (typeField)
                {
                    const std::string &typeName = typeField->asString("value.type");
                    if (auto parsed = parseValueType(typeName))
                    {
                        valueType = *parsed;
                    }
                    else
                    {
                        throw std::runtime_error("Unknown value type in JSON: " + typeName);
                    }
                }
                TimingClock::time_point valueSymbolStart;
                if (timingEnabled)
                {
                    valueSymbolStart = TimingClock::now();
                }
                const bool temporary = !symField;
                SymbolId valueSym = temporary ? SymbolId::invalid() : graph.internSymbol(symbol);
                if (timingEnabled)
                {
                    const auto now = TimingClock::now();
                    valuesSymbolMs += toMillis(now - valueSymbolStart);
                }
                if (!temporary && !valueSym.valid())
                {
                    throw std::runtime_error("Value symbol already bound to value/operation: " + symbol);
                }
                TimingClock::time_point valueCreateStart;
                if (timingEnabled)
                {
                    valueCreateStart = TimingClock::now();
                }
                std::vector<int64_t> valueShape;
                if (shapeField)
                {
                    for (const auto &dimEntry : shapeField->asArray("value.shape"))
                    {
                        valueShape.push_back(dimEntry.asInt("value.shape[]"));
                    }
                }
                ValueId valueId = graph.createTemporaryValue(valueSym, static_cast<int32_t>(width), isSigned,
                                                              valueType, valueShape, domain);
                const uint32_t localId = parseLocalId(*idField, "value.id");
                if (!valueIds.insert(localId, valueId))
                    throw std::runtime_error("Duplicate value ID: " + std::to_string(localId));
                hasDefUsers = hasDefUsers || defField || usersField;
                if (timingEnabled)
                {
                    const auto now = TimingClock::now();
                    valuesCreateMs += toMillis(now - valueCreateStart);
                }

                bool isInput = inField->asBool("value.in");
                bool isOutput = outField->asBool("value.out");
                bool isInout = false;
                if (inoutField)
                {
                    isInout = inoutField->asBool("value.inout");
                }
                if (isInout && (isInput || isOutput))
                {
                    throw std::runtime_error("Value cannot be both inout and input/output in JSON");
                }
                if (temporary && (isInput || isOutput || isInout))
                {
                    throw std::runtime_error("Temporary value cannot be a graph port in JSON");
                }

                if (isInput)
                {
                    declaredInputs.insert(valueSym.value);
                }
                if (isOutput)
                {
                    declaredOutputs.insert(valueSym.value);
                }
                if (isInout)
                {
                    declaredInouts.insert(valueSym.value);
                }

                if (dbgField)
                {
                    TimingClock::time_point valueLocStart;
                    if (timingEnabled)
                    {
                        valueLocStart = TimingClock::now();
                    }
                    if (auto loc = parseSrcLoc(*dbgField, "value.loc"))
                    {
                        graph.setValueSrcLoc(valueId, std::move(*loc));
                    }
                    if (timingEnabled)
                    {
                        const auto now = TimingClock::now();
                        valuesLocMs += toMillis(now - valueLocStart);
                        ++valuesLocCount;
                    }
                }
                ++valuesCount;
                if (progressStep > 0 && (valuesCount % progressStep) == 0)
                {
                    const auto now = TimingClock::now();
                    std::ostringstream details;
                    details << "symbol=" << graphSymbol
                            << " count=" << valuesCount
                            << " elapsed=" << toMillis(now - valuesStart) << "ms";
                    logJsonTiming("load_json.values.progress", toMillis(now - valuesStart), details.str());
                }
            }
            totalValues += valuesCount;
            if (timingEnabled)
            {
                valuesEnd = TimingClock::now();
            }

            std::size_t portsInCount = 0;
            std::size_t portsOutCount = 0;
            std::size_t portsInoutCount = 0;
            double portsInParseMs = 0.0;
            double portsOutParseMs = 0.0;
            double portsInoutParseMs = 0.0;
            double portsInBindMs = 0.0;
            double portsOutBindMs = 0.0;
            double portsInoutBindMs = 0.0;
            if (auto portsIt = graphObj.find("ports"); portsIt != graphObj.end())
            {
                const auto &portsObj = portsIt->second.asObject("graph.ports");
                std::vector<Port> inputPorts;
                std::vector<Port> outputPorts;
                std::vector<InoutPort> inoutPorts;
                auto parsePortArray = [&](std::string_view key, bool isInput)
                {
                    auto arrayIt = portsObj.find(key);
                    if (arrayIt == portsObj.end())
                    {
                        return;
                    }
                    const std::string context = std::string("graph.ports.") + std::string(key);
                    const auto &portArray = arrayIt->second.asArray(context);
                    if (isInput)
                    {
                        inputPorts.reserve(inputPorts.size() + portArray.size());
                    }
                    else
                    {
                        outputPorts.reserve(outputPorts.size() + portArray.size());
                    }
                    for (const auto &entry : portArray)
                    {
                        const auto &portObj = entry.asObject("graph.port");
                        TimingClock::time_point portStart;
                        if (timingEnabled)
                        {
                            portStart = TimingClock::now();
                        }
                        auto nameField = portObj.find("name");
                        auto valField = portObj.find("val");
                        if (nameField == portObj.end() || valField == portObj.end())
                        {
                            throw std::runtime_error("Port entry missing name or val");
                        }
                        const std::string &portNameText = nameField->second.asString("graph.port.name");
                        if (portNameText.empty())
                        {
                            throw std::runtime_error("Port name is empty");
                        }
                        const auto valueId = parseValueRef(valField->second, "graph.port.val");
                        if (isInput)
                        {
                            inputPorts.push_back(Port{portNameText, valueId});
                        }
                        else
                        {
                            outputPorts.push_back(Port{portNameText, valueId});
                        }
                        if (timingEnabled)
                        {
                            const auto now = TimingClock::now();
                            const double delta = toMillis(now - portStart);
                            if (isInput)
                            {
                                portsInParseMs += delta;
                            }
                            else
                            {
                                portsOutParseMs += delta;
                            }
                        }
                    }
                };
                parsePortArray("in", true);
                parsePortArray("out", false);

                auto inoutIt = portsObj.find("inout");
                if (inoutIt != portsObj.end())
                {
                    const auto &portArray = inoutIt->second.asArray("graph.ports.inout");
                    inoutPorts.reserve(inoutPorts.size() + portArray.size());
                    for (const auto &entry : portArray)
                    {
                        const auto &portObj = entry.asObject("graph.inout_port");
                        TimingClock::time_point portStart;
                        if (timingEnabled)
                        {
                            portStart = TimingClock::now();
                        }
                        auto nameField = portObj.find("name");
                        auto inField = portObj.find("in");
                        auto outField = portObj.find("out");
                        auto oeField = portObj.find("oe");
                        if (nameField == portObj.end() || inField == portObj.end() ||
                            outField == portObj.end() || oeField == portObj.end())
                        {
                            throw std::runtime_error("Inout port entry missing name/in/out/oe");
                        }
                        const std::string &portNameText = nameField->second.asString("graph.port.name");
                        if (portNameText.empty())
                        {
                            throw std::runtime_error("Inout port name is empty");
                        }
                        const auto inValue = parseValueRef(inField->second, "graph.port.in");
                        const auto outValue = parseValueRef(outField->second, "graph.port.out");
                        const auto oeValue = parseValueRef(oeField->second, "graph.port.oe");
                        inoutPorts.push_back(InoutPort{portNameText, inValue, outValue, oeValue});
                        if (timingEnabled)
                        {
                            const auto now = TimingClock::now();
                            portsInoutParseMs += toMillis(now - portStart);
                        }
                    }
                }

                portsInCount = inputPorts.size();
                portsOutCount = outputPorts.size();
                portsInoutCount = inoutPorts.size();

                if (!inputPorts.empty())
                {
                    TimingClock::time_point bindStart;
                    if (timingEnabled)
                    {
                        bindStart = TimingClock::now();
                    }
                    graph.bindInputPorts(inputPorts);
                    if (timingEnabled)
                    {
                        const auto now = TimingClock::now();
                        portsInBindMs = toMillis(now - bindStart);
                    }
                }
                if (!outputPorts.empty())
                {
                    TimingClock::time_point bindStart;
                    if (timingEnabled)
                    {
                        bindStart = TimingClock::now();
                    }
                    graph.bindOutputPorts(outputPorts);
                    if (timingEnabled)
                    {
                        const auto now = TimingClock::now();
                        portsOutBindMs = toMillis(now - bindStart);
                    }
                }
                if (!inoutPorts.empty())
                {
                    TimingClock::time_point bindStart;
                    if (timingEnabled)
                    {
                        bindStart = TimingClock::now();
                    }
                    graph.bindInoutPorts(inoutPorts);
                    if (timingEnabled)
                    {
                        const auto now = TimingClock::now();
                        portsInoutBindMs = toMillis(now - bindStart);
                    }
                }
            }
            else
            {
                throw std::runtime_error("Graph JSON missing ports object");
            }

            for (const auto &port : graph.inputPorts())
            {
                Value value = graph.getValue(port.value);
                if (!declaredInputs.contains(value.symbol().value))
                {
                    throw std::runtime_error("Input port missing isInput=true flag for value: " + std::string(graph.symbolText(value.symbol())));
                }
            }
            for (const auto &symbolValue : declaredInputs)
            {
                SymbolId sym{symbolValue};
                ValueId valueId = graph.findValue(sym);
                if (!valueId.valid())
                {
                    throw std::runtime_error("Value marked in=true but not bound to input port");
                }
                Value value = graph.getValue(valueId);
                if (!value.isInput())
                {
                    throw std::runtime_error("Value marked in=true but not bound to input port: " + std::string(graph.symbolText(sym)));
                }
            }

            for (const auto &port : graph.outputPorts())
            {
                Value value = graph.getValue(port.value);
                if (!declaredOutputs.contains(value.symbol().value))
                {
                    throw std::runtime_error("Output port missing isOutput=true flag for value: " + std::string(graph.symbolText(value.symbol())));
                }
            }
            for (const auto &symbolValue : declaredOutputs)
            {
                SymbolId sym{symbolValue};
                ValueId valueId = graph.findValue(sym);
                if (!valueId.valid())
                {
                    throw std::runtime_error("Value marked out=true but not bound to output port");
                }
                Value value = graph.getValue(valueId);
                if (!value.isOutput())
                {
                    throw std::runtime_error("Value marked out=true but not bound to output port: " + std::string(graph.symbolText(sym)));
                }
            }

            for (const auto &port : graph.inoutPorts())
            {
                Value inValue = graph.getValue(port.in);
                Value outValue = graph.getValue(port.out);
                Value oeValue = graph.getValue(port.oe);
                if (inValue.isInput() || inValue.isOutput() || outValue.isInput() ||
                    outValue.isOutput() || oeValue.isInput() || oeValue.isOutput())
                {
                    throw std::runtime_error("Inout port values must not be marked as input/output");
                }
                if (!inValue.isInout() || !outValue.isInout() || !oeValue.isInout())
                {
                    throw std::runtime_error("Inout port values must be marked as inout");
                }
            }

            for (const auto &symbolValue : declaredInouts)
            {
                SymbolId sym{symbolValue};
                ValueId valueId = graph.findValue(sym);
                if (!valueId.valid())
                {
                    throw std::runtime_error("Value marked inout=true not found in graph");
                }
                bool seen = false;
                for (const auto &port : graph.inoutPorts())
                {
                    if (port.in == valueId || port.out == valueId || port.oe == valueId)
                    {
                        seen = true;
                        break;
                    }
                }
                if (!seen)
                {
                    throw std::runtime_error("Value marked inout=true but not bound to inout port");
                }
            }
            totalPortsIn += portsInCount;
            totalPortsOut += portsOutCount;
            totalPortsInout += portsInoutCount;
            if (timingEnabled)
            {
                portsEnd = TimingClock::now();
            }

            std::size_t opsCount = 0;
            std::size_t opsInRefs = 0;
            std::size_t opsOutRefs = 0;
            std::size_t opsAttrCount = 0;
            double opsSymbolMs = 0.0;
            double opsCreateMs = 0.0;
            double opsInputsMs = 0.0;
            double opsOutputsMs = 0.0;
            double opsAttrsMs = 0.0;
            double opsLocMs = 0.0;
            TimingClock::time_point opsStart;
            if (timingEnabled)
            {
                opsStart = TimingClock::now();
            }
            if (opsArray)
            {
                for (auto record = opsArray->begin(), end = opsArray->end(); record != end; ++record)
                {
                    static constexpr std::string_view fields[] = {"attrs", "id", "in", "kind", "loc", "out", "sym"};
                    static_assert(std::ranges::is_sorted(fields));
                    std::array<std::optional<JsonValue>, std::size(fields)> storage;
                    const auto [attrsField, idField, inField, kindField, dbgField, outField, symField] =
                        record.recordFields("operation", fields, storage);
                    if (!kindField)
                    {
                        throw std::runtime_error("Operation missing kind");
                    }
                    const auto& kindName = kindField->asString("operation.kind");
                    const auto kind = parseOperationKind(kindName);
                    if (!kind)
                    {
                        throw std::runtime_error("Unknown operation kind: " + kindName);
                    }

                    if (!idField) throw std::runtime_error("Operation entry missing id");

                    std::string opSymbol;
                    if (symField)
                    {
                        opSymbol = symField->asString("operation.sym");
                        if (opSymbol.empty())
                            throw std::runtime_error("Operation symbol is empty");
                    }
                    TimingClock::time_point opSymbolStart;
                    if (timingEnabled)
                    {
                        opSymbolStart = TimingClock::now();
                    }
                    const bool temporary = !symField;
                    SymbolId opSym = temporary ? SymbolId::invalid() : graph.internSymbol(opSymbol);
                    if (timingEnabled)
                    {
                        const auto now = TimingClock::now();
                        opsSymbolMs += toMillis(now - opSymbolStart);
                    }
                    if (!temporary && !opSym.valid())
                    {
                        throw std::runtime_error("Operation symbol already bound to value/operation: " + opSymbol);
                    }
                    TimingClock::time_point opCreateStart;
                    if (timingEnabled)
                    {
                        opCreateStart = TimingClock::now();
                    }
                    OperationId opId = temporary ? graph.createTemporaryOperation(*kind) :
                        graph.createOperation(*kind, opSym);
                    const uint32_t localId = parseLocalId(*idField, "operation.id");
                    if (!operationIds.insert(localId, opId))
                        throw std::runtime_error("Duplicate operation ID: " + std::to_string(localId));
                    if (timingEnabled)
                    {
                        const auto now = TimingClock::now();
                        opsCreateMs += toMillis(now - opCreateStart);
                    }

                    const JsonValue::Array *inputsArray = nullptr;
                    if (inField)
                    {
                        inputsArray = &inField->asArray("operation.in");
                        graph.reserveOpOperandCapacity(opId, inputsArray->size());
                    }

                    TimingClock::time_point opInputsStart;
                    if (timingEnabled)
                    {
                        opInputsStart = TimingClock::now();
                    }
                    if (inputsArray)
                    {
                        for (const auto &entry : *inputsArray)
                        {
                            const auto valueId = parseValueRef(entry, "operation.in[]");
                            graph.addOperand(opId, valueId);
                            ++opsInRefs;
                        }
                    }
                    if (timingEnabled)
                    {
                        const auto now = TimingClock::now();
                        opsInputsMs += toMillis(now - opInputsStart);
                    }

                    const JsonValue::Array *outputsArray = nullptr;
                    if (outField)
                    {
                        outputsArray = &outField->asArray("operation.out");
                        graph.reserveOpResultCapacity(opId, outputsArray->size());
                    }

                    TimingClock::time_point opOutputsStart;
                    if (timingEnabled)
                    {
                        opOutputsStart = TimingClock::now();
                    }
                    if (outputsArray)
                    {
                        for (const auto &entry : *outputsArray)
                        {
                            const auto valueId = parseValueRef(entry, "operation.out[]");
                            graph.addResult(opId, valueId);
                            ++opsOutRefs;
                        }
                    }
                    if (timingEnabled)
                    {
                        const auto now = TimingClock::now();
                        opsOutputsMs += toMillis(now - opOutputsStart);
                    }

                    if (attrsField)
                    {
                        TimingClock::time_point opAttrsStart;
                        if (timingEnabled)
                        {
                            opAttrsStart = TimingClock::now();
                        }
                        const auto &attrsObj = attrsField->asObject("operation.attrs");
                        graph.reserveOpAttrCapacity(opId, attrsObj.size());
                        for (const auto &[attrName, attrValue] : attrsObj)
                        {
                            if (attrName == "f54.activity")
                            {
                                continue;
                            }
                            if (std::ranges::binary_search(legacyGrhsimOpAttrs, attrName))
                            {
                                rejectLegacyGrhsimCheckpoint("operation attribute key", attrName);
                            }
                            auto attr = parseAttributeValue(attrValue);
                            if (kindName == "grhsim.fixedPoint" && attrName == "bodyGraph")
                            {
                                if (const auto *body = std::get_if<std::string>(&attr);
                                    body && isLegacyFixedPointBody(*body))
                                {
                                    rejectLegacyGrhsimCheckpoint("fixed-point body reference", *body);
                                }
                            }
                            graph.setAttr(opId, attrName, std::move(attr));
                            ++opsAttrCount;
                        }
                        if (timingEnabled)
                        {
                            const auto now = TimingClock::now();
                            opsAttrsMs += toMillis(now - opAttrsStart);
                        }
                    }

                    if (dbgField)
                    {
                        TimingClock::time_point opLocStart;
                        if (timingEnabled)
                        {
                            opLocStart = TimingClock::now();
                        }
                        if (auto loc = parseSrcLoc(*dbgField, "operation.loc"))
                        {
                            if (loc->origin == "transform" && loc->pass == "grhsim-stage1-import")
                            {
                                rejectLegacyGrhsimCheckpoint("operation source label", loc->pass);
                            }
                            graph.setOpSrcLoc(opId, std::move(*loc));
                        }
                        if (timingEnabled)
                        {
                            const auto now = TimingClock::now();
                            opsLocMs += toMillis(now - opLocStart);
                        }
                    }
                    ++opsCount;
                    if (progressStep > 0 && (opsCount % progressStep) == 0)
                    {
                        const auto now = TimingClock::now();
                        std::ostringstream details;
                        details << "symbol=" << graphSymbol
                                << " count=" << opsCount
                                << " elapsed=" << toMillis(now - opsStart) << "ms";
                        logJsonTiming("load_json.ops.progress", toMillis(now - opsStart), details.str());
                    }
                }
            }

            if (const auto tree = graphObj.find("semanticTree"); tree != graphObj.end()) {
                struct Membership {
                    SemanticId node;
                    uint32_t next;
                };
                std::vector<uint32_t> operationHeads(opsCount + 1), valueHeads(valuesCount + 1);
                std::vector<Membership> memberships(1);
                const auto append = [&](auto &heads, uint32_t index, SemanticId node) {
                    if (memberships.size() >= std::numeric_limits<uint32_t>::max())
                        throw std::runtime_error("Too many SemanticTree memberships");
                    if (index >= heads.size()) heads.resize(static_cast<std::size_t>(index) + 1);
                    memberships.push_back({node, heads[index]});
                    heads[index] = static_cast<uint32_t>(memberships.size() - 1);
                };
                for (const auto &entry : tree->second.asObject("semanticTree").at("nodes").asArray("semanticTree.nodes")) {
                    const auto &node = entry.asObject("semanticTree.nodes[]");
                    const auto id = parseLocalId(node.at("id"), "semanticTree.node.id");
                    std::unordered_set<uint32_t> seenOps;
                    for (const auto &member : node.at("ops").asArray("semanticTree.node.ops")) {
                        const auto local = parseLocalId(member, "semanticTree.node.ops[]");
                        if (!seenOps.insert(local).second) throw std::runtime_error("Duplicate SemanticTree Node operation");
                        const auto op = parseOperationRef(member, "semanticTree.node.ops[]");
                        append(operationHeads, op.index, id);
                    }
                    if (const auto anchors = node.find("anchors"); anchors != node.end()) {
                        std::unordered_set<uint32_t> seenValues;
                        for (const auto &anchor : anchors->second.asArray("semanticTree.node.anchors")) {
                            const auto local = parseLocalId(anchor, "semanticTree.node.anchors[]");
                            if (!seenValues.insert(local).second) throw std::runtime_error("Duplicate SemanticTree Node anchor");
                            const auto value = parseValueRef(anchor, "semanticTree.node.anchors[]");
                            append(valueHeads, value.index, id);
                        }
                    }
                }
                // A shared op can belong to many Nodes. Publish each complete
                // reverse row once, instead of repeatedly copying its prefix.
                std::vector<SemanticId> ids;
                const auto collect = [&](const auto &heads, uint32_t index) {
                    ids.clear();
                    for (auto member = index < heads.size() ? heads[index] : 0; member; member = memberships[member].next)
                        ids.push_back(memberships[member].node);
                    std::sort(ids.begin(), ids.end());
                };
                for (const auto op : graph.operations()) {
                    collect(operationHeads, op.index);
                    if (!ids.empty()) graph.setOpSemanticIds(op, ids);
                }
                for (const auto value : graph.values()) {
                    collect(valueHeads, value.index);
                    if (!ids.empty()) graph.setValueSemanticIds(value, ids);
                }
                const auto &treeObject = tree->second.asObject("semanticTree");
                if (const auto references = treeObject.find("boundaryUses"); references != treeObject.end()) {
                    for (const auto &entry : references->second.asArray("semanticTree.boundaryUses")) {
                        const auto &reference = entry.asObject("semanticTree.boundaryUses[]");
                        SemanticBoundaryUse use;
                        use.source = parseLocalId(reference.at("source"), "boundaryUse.source");
                        use.target = parseLocalId(reference.at("target"), "boundaryUse.target");
                        if (reference.at("value").asInt("boundaryUse.value") != 0)
                            use.value = parseValueRef(reference.at("value"), "boundaryUse.value");
                        if (reference.at("user").asInt("boundaryUse.user") != 0)
                            use.user = parseOperationRef(reference.at("user"), "boundaryUse.user");
                        const auto operand = reference.at("operandIndex").asInt("boundaryUse.operandIndex");
                        if (operand < 0 || static_cast<uint64_t>(operand) > std::numeric_limits<uint32_t>::max())
                            throw std::runtime_error("boundaryUse.operandIndex is outside uint32");
                        use.operandIndex = static_cast<uint32_t>(operand);
                        use.kind = reference.at("kind").asString("boundaryUse.kind");
                        graph.addSemanticBoundaryUse(std::move(use));
                    }
                }
                const auto errors = graph.validateSemanticTree();
                if (!errors.empty()) throw std::runtime_error("Invalid SemanticTree: " + errors.front());
            }

            // Def/use lists are redundant, checkable topology facts.
            // Operation edges are authoritative for rebuilding the graph.
            if (hasDefUsers)
            {
                for (const auto &valueEntry : valuesArray)
                {
                    const auto &valueObj = valueEntry.asObject("value");
                    const uint32_t valueLocalId = parseLocalId(valueObj.at("id"), "value.id");
                    const auto valueId = valueIds.lookup(valueLocalId);
                    if (!valueId)
                        throw std::runtime_error("Value ID table is incomplete");
                    const auto defIt = valueObj.find("def");
                    const OperationId actualDef = graph.valueDef(valueId);
                    if (defIt != valueObj.end())
                    {
                        const OperationId encodedDef = parseOperationRef(defIt->second, "value.def");
                        if (encodedDef != actualDef)
                            throw std::runtime_error("Value defining operation ID does not match operation edges");
                    }

                    const auto usersIt = valueObj.find("users");
                    if (usersIt == valueObj.end()) continue;
                    // All references have been resolved in this graph. Operation
                    // indices are unique throughout the load, even for sparse IDs.
                    std::vector<std::pair<uint32_t, std::size_t>> encodedUsers;
                    for (const auto &userEntry : usersIt->second.asArray("value.users"))
                    {
                        const auto &userObj = userEntry.asObject("value.users[]");
                        const auto opIt = userObj.find("op");
                        const auto idxIt = userObj.find("idx");
                        if (opIt == userObj.end() || idxIt == userObj.end())
                            throw std::runtime_error("Value user entry missing op or idx");
                        const int64_t idx = idxIt->second.asInt("value.users[].idx");
                        if (idx < 0 || static_cast<uint64_t>(idx) > std::numeric_limits<std::size_t>::max())
                            throw std::runtime_error("Value user operand index is invalid");
                        const OperationId operation = parseOperationRef(opIt->second, "value.users[].op");
                        encodedUsers.emplace_back(operation.index, static_cast<std::size_t>(idx));
                    }
                    std::vector<std::pair<uint32_t, std::size_t>> actualUsers;
                    for (const auto &user : graph.valueUsers(valueId))
                        actualUsers.emplace_back(user.operation.index, user.operandIndex);
                    std::sort(encodedUsers.begin(), encodedUsers.end());
                    std::sort(actualUsers.begin(), actualUsers.end());
                    if (encodedUsers != actualUsers)
                        throw std::runtime_error("Value user list does not match operation edges");
                }
            }
            totalOps += opsCount;
            if (timingEnabled)
            {
                opsEnd = TimingClock::now();
                std::ostringstream details;
                details << "symbol=" << graphSymbol
                        << " declared=" << declaredCount
                        << " values=" << valuesCount
                        << " ops=" << opsCount
                        << " ports_in=" << portsInCount
                        << " ports_out=" << portsOutCount
                        << " ports_inout=" << portsInoutCount
                        << " phase_ms=decl:" << toMillis(declaredEnd - graphStart)
                        << ",vals:" << toMillis(valuesEnd - declaredEnd)
                        << ",ports:" << toMillis(portsEnd - valuesEnd)
                        << ",ops:" << toMillis(opsEnd - portsEnd)
                        << " values_ms=symbol:" << valuesSymbolMs
                        << ",create:" << valuesCreateMs
                        << ",loc:" << valuesLocMs
                        << " values_loc=" << valuesLocCount
                        << " ports_ms=parse_in:" << portsInParseMs
                        << ",parse_out:" << portsOutParseMs
                        << ",parse_inout:" << portsInoutParseMs
                        << ",bind_in:" << portsInBindMs
                        << ",bind_out:" << portsOutBindMs
                        << ",bind_inout:" << portsInoutBindMs
                        << " ops_ms=sym:" << opsSymbolMs
                        << ",create:" << opsCreateMs
                        << ",in:" << opsInputsMs
                        << ",out:" << opsOutputsMs
                        << ",attrs:" << opsAttrsMs
                        << ",loc:" << opsLocMs
                        << " ops_refs=in:" << opsInRefs
                        << ",out:" << opsOutRefs
                        << " ops_attrs=" << opsAttrCount;
                logJsonTiming("load_json.graph", toMillis(opsEnd - graphStart), details.str());
            }
        }
        if (timingEnabled)
        {
            const auto graphsEnd = TimingClock::now();
            std::ostringstream details;
            details << "graphs=" << totalGraphs
                    << " declared=" << totalDeclared
                    << " values=" << totalValues
                    << " ops=" << totalOps
                    << " ports_in=" << totalPortsIn
                    << " ports_out=" << totalPortsOut
                    << " ports_inout=" << totalPortsInout;
            logJsonTiming("load_json.graphs", toMillis(graphsEnd - graphsStart), details.str());
        }

        TimingClock::time_point designStart;
        if (timingEnabled)
        {
            designStart = TimingClock::now();
        }
        auto declaredIt = rootObj.find("declaredSymbols");
        if (declaredIt == rootObj.end())
        {
            throw std::runtime_error("Design JSON missing declaredSymbols");
        }
        std::size_t designDeclared = 0;
        for (const auto &entry : declaredIt->second.asArray("design.declaredSymbols"))
        {
            const std::string name = entry.asString("design.declaredSymbols[]");
            if (name.empty())
            {
                throw std::runtime_error("Design declared symbol is empty");
            }
            design.addDeclaredSymbol(design.internSymbol(name));
            ++designDeclared;
        }

        std::size_t designAliases = 0;
        if (auto aliasesIt = rootObj.find("aliases"); aliasesIt != rootObj.end())
        {
            for (const auto &[alias, value] : aliasesIt->second.asObject("design.aliases"))
            {
                if (alias.empty())
                {
                    throw std::runtime_error("Design alias is empty");
                }
                const std::string target = value.asString("design.aliases[]");
                if (target.empty())
                {
                    throw std::runtime_error("Design alias target is empty");
                }
                Graph *graph = design.findGraph(target);
                if (!graph)
                {
                    throw std::runtime_error("Design alias target graph not found: " + target);
                }
                design.registerGraphAlias(alias, *graph);
                ++designAliases;
            }
        }

        std::size_t designTops = 0;
        if (auto topIt = rootObj.find("tops"); topIt != rootObj.end())
        {
            for (const auto &entry : topIt->second.asArray("design.tops"))
            {
                design.markAsTop(entry.asString("design.tops[]"));
                ++designTops;
            }
        }

        for (const auto &[name, graph] : design.graphs())
        {
            for (const auto op : graph->operations())
            {
                auto problem = verifyOpDefinition(*graph, op);
                if (problem.empty())
                {
                    const auto* definition = findOpDefinition(graph->opKind(op));
                    try
                    {
                        problem = definition->verifyInGraph(design, *graph, op);
                    }
                    catch (const std::exception& error)
                    {
                        problem = error.what();
                    }
                }
                if (!problem.empty())
                    throw std::runtime_error(name + ": " + graph->operationDisplayName(op) + ": " + problem);
            }
        }

        if (timingEnabled)
        {
            const auto designEnd = TimingClock::now();
            std::ostringstream details;
            details << "declared=" << designDeclared
                    << " aliases=" << designAliases
                    << " tops=" << designTops;
            logJsonTiming("load_json.design", toMillis(designEnd - designStart), details.str());
            const auto totalEnd = TimingClock::now();
            logJsonTiming("load_json.total", toMillis(totalEnd - totalStart));
        }

        return design;
    }

    Design LoadJson::load(std::string_view json)
    {
        return loadDesignJson([&] { return parseJson(json); }, json.size());
    }

    Design LoadJson::loadFile(const std::filesystem::path &path)
    {
        auto file = std::make_shared<JsonFileInput>(path);
        return loadDesignJson([&] { return JsonFileParser(file).parse(); }, file->size());
    }

    Design Design::fromJsonString(std::string_view json)
    {
        LoadJson loader;
        return loader.load(json);
    }

} // namespace wolvrix::lib::core
