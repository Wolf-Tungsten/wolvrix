#include "core/load.hpp"
#include "core/op_descriptor.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iomanip>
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
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace wolvrix::lib::load
{

    namespace
    {

        using wolvrix::lib::grh::AttributeValue;
        using wolvrix::lib::grh::Graph;
        using wolvrix::lib::grh::Design;
        using wolvrix::lib::grh::OperationId;
        using wolvrix::lib::grh::OperationKind;
        using wolvrix::lib::grh::Port;
        using wolvrix::lib::grh::InoutPort;
        using wolvrix::lib::grh::SymbolId;
        using wolvrix::lib::grh::Value;
        using wolvrix::lib::grh::ValueId;
        using wolvrix::lib::grh::attributeValueIsJsonSerializable;
        using wolvrix::lib::grh::parseOperationKind;
        using wolvrix::lib::grh::SrcLoc;

        using TimingClock = std::chrono::steady_clock;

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
            using Object = std::map<std::string, JsonValue, std::less<>>;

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
                while (current_ != end_ && std::isspace(static_cast<unsigned char>(*current_)))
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

            uint64_t size() const { return size_; }
            uint64_t position() const { return position_; }

            void seek(uint64_t offset)
            {
                if (offset > size_) throw std::runtime_error("JSON file offset exceeds file size");
                position_ = offset;
            }

            int peek()
            {
                if (position_ == size_) return -1;
                if (position_ < bufferOffset_ || position_ - bufferOffset_ >= buffered_)
                {
                    stream_.clear();
                    stream_.seekg(static_cast<std::streamoff>(position_));
                    const auto length = static_cast<std::streamsize>(
                        std::min<uint64_t>(buffer_.size(), size_ - position_));
                    stream_.read(buffer_.data(), length);
                    if (stream_.gcount() != length)
                        throw std::runtime_error("Failed to read JSON file");
                    bufferOffset_ = position_;
                    buffered_ = static_cast<std::size_t>(length);
                }
                return static_cast<unsigned char>(buffer_[position_ - bufferOffset_]);
            }

            int take()
            {
                const int value = peek();
                if (value != -1) ++position_;
                return value;
            }

        private:
            std::ifstream stream_;
            std::array<char, 64 * 1024> buffer_{};
            uint64_t size_ = 0;
            uint64_t position_ = 0;
            uint64_t bufferOffset_ = 0;
            std::size_t buffered_ = 0;
        };

        // Arrays retain only a file interval and element count. Their iterators
        // materialize one record, including nested lazy arrays, at a time.
        class JsonFileParser
        {
        public:
            explicit JsonFileParser(std::shared_ptr<JsonFileInput> file) : file_(std::move(file)) {}

            JsonValue parse()
            {
                file_->seek(0);
                skipWhitespace();
                auto result = parseValue(true);
                skipWhitespace();
                if (file_->peek() != -1)
                    throw std::runtime_error("Trailing characters after JSON document");
                return result;
            }

            JsonValue parseElement(uint64_t offset)
            {
                file_->seek(offset);
                skipWhitespace();
                return parseValue(true);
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
            JsonValue parseValue(bool materialize)
            {
                switch (file_->peek())
                {
                case '{': return parseObject(materialize);
                case '[': return parseArray(materialize);
                case '"': return parseString(materialize);
                case 't': return parseLiteral("true", JsonValue{true}, materialize);
                case 'f': return parseLiteral("false", JsonValue{false}, materialize);
                case 'n': return parseLiteral("null", JsonValue{nullptr}, materialize);
                case -1: throw std::runtime_error("Unexpected end of JSON input");
                default:
                    if (file_->peek() == '-' || digit(file_->peek())) return parseNumber(materialize);
                    throw std::runtime_error("Invalid JSON value");
                }
            }

            JsonValue parseObject(bool materialize)
            {
                JsonValue::Object object;
                expect('{');
                skipWhitespace();
                if (consume('}')) return JsonValue{std::move(object)};
                while (true)
                {
                    skipWhitespace();
                    auto key = parseString(materialize);
                    skipWhitespace();
                    expect(':');
                    skipWhitespace();
                    auto value = parseValue(materialize);
                    if (materialize)
                        object.emplace(std::move(std::get<std::string>(key.value)), std::move(value));
                    skipWhitespace();
                    if (consume('}')) break;
                    expect(',');
                }
                return JsonValue{std::move(object)};
            }

            JsonValue parseArray(bool materialize)
            {
                expect('[');
                skipWhitespace();
                JsonArray array;
                array.offset = file_->position();
                if (!consume(']'))
                {
                    while (true)
                    {
                        parseValue(false);
                        ++array.count;
                        skipWhitespace();
                        if (consume(']')) break;
                        expect(',');
                        skipWhitespace();
                    }
                }
                if (materialize) array.file = file_;
                return JsonValue{std::move(array)};
            }

            JsonValue parseString(bool materialize)
            {
                expect('"');
                std::string token;
                if (materialize) token.push_back('"');
                while (true)
                {
                    const int value = file_->take();
                    if (value == -1) throw std::runtime_error("Unterminated JSON string");
                    const char ch = static_cast<char>(value);
                    if (materialize) token.push_back(ch);
                    if (ch == '"') break;
                    if (value < 0x20) throw std::runtime_error("Invalid control character in string");
                    if (ch != '\\') continue;
                    const int escaped = file_->take();
                    if (escaped == -1) throw std::runtime_error("Invalid escape sequence");
                    if (materialize) token.push_back(static_cast<char>(escaped));
                    switch (escaped)
                    {
                    case '"': case '\\': case '/': case 'b': case 'f': case 'n': case 'r': case 't': break;
                    case 'u':
                        for (unsigned i = 0; i < 4; ++i)
                        {
                            const int hex = file_->take();
                            if (!digit(hex) && !(hex >= 'a' && hex <= 'f') && !(hex >= 'A' && hex <= 'F'))
                                throw std::runtime_error("Invalid unicode escape");
                            if (materialize) token.push_back(static_cast<char>(hex));
                        }
                        break;
                    default: throw std::runtime_error("Invalid escape sequence");
                    }
                }
                // Reuse the text parser's Unicode and escape representation.
                return materialize ? parseJson(token) : JsonValue{nullptr};
            }

            JsonValue parseNumber(bool materialize)
            {
                std::string token;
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
                    append();
                    if (!digit(file_->peek())) throw std::runtime_error("Invalid JSON number");
                    while (digit(file_->peek())) append();
                }
                if (file_->peek() == 'e' || file_->peek() == 'E')
                {
                    append();
                    if (file_->peek() == '+' || file_->peek() == '-') append();
                    if (!digit(file_->peek())) throw std::runtime_error("Invalid JSON number");
                    while (digit(file_->peek())) append();
                }
                auto result = parseJson(token);
                return materialize ? std::move(result) : JsonValue{nullptr};
            }

            JsonValue parseLiteral(std::string_view literal, JsonValue value, bool materialize)
            {
                for (const char expected : literal)
                    if (file_->take() != expected) throw std::runtime_error("Invalid JSON literal");
                return materialize ? std::move(value) : JsonValue{nullptr};
            }

            static bool digit(int ch) { return ch >= '0' && ch <= '9'; }

            void skipWhitespace()
            {
                while (file_->peek() != -1 && std::isspace(static_cast<unsigned char>(file_->peek())))
                    file_->take();
            }

            bool consume(char ch)
            {
                if (file_->peek() != ch) return false;
                file_->take();
                return true;
            }

            void expect(char ch)
            {
                if (!consume(ch)) throw std::runtime_error("Unexpected character in JSON stream");
            }

            std::shared_ptr<JsonFileInput> file_;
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
                    value_ = std::make_unique<JsonValue>(JsonFileParser(array_->file).parseElement(offset_));
                    next_ = array_->file->position();
                }
                return *value_;
            }

            Iterator &operator++()
            {
                if (array_->file)
                {
                    operator*();
                    if (index_ + 1 < array_->count)
                        offset_ = JsonFileParser(array_->file).nextElement(next_);
                    value_.reset();
                }
                ++index_;
                return *this;
            }

            bool operator!=(const Iterator &other) const { return index_ != other.index_; }

        private:
            const JsonArray *array_;
            std::size_t index_;
            uint64_t offset_;
            uint64_t next_ = 0;
            std::unique_ptr<JsonValue> value_;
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
                if (!attributeValueIsJsonSerializable(attr))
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
                    throw std::runtime_error("Unknown SemanticTree v5 field: " + key);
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
            const auto next = object.find("nextNodeId");
            tree.setNextNodeId(next == object.end() ? tree.nextNodeId() :
                              parseId(next->second, "semanticTree.nextNodeId"));
            tree.setNamesFlattened(object.at("namesFlattened").asBool("semanticTree.namesFlattened"));
        }

    } // namespace

    template<typename Parse>
    static wolvrix::lib::grh::Design loadDesignJson(Parse &&parse, uint64_t bytes)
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
        const auto formatVersion = rootObj.find("formatVersion");
        if (formatVersion == rootObj.end() || formatVersion->second.asInt("design.formatVersion") != 5)
            throw std::runtime_error("Unsupported GRH JSON; expected formatVersion 5; regenerate the checkpoint from source");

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
            if (graphObj.find("formatVersion") != graphObj.end())
                throw std::runtime_error("Graph formatVersion is not part of GRH JSON v5");
            if (graphObj.contains("semanticBindings"))
                throw std::runtime_error("GRH JSON v5 does not accept legacy semanticBindings; regenerate from source");
            std::unordered_map<std::string, uint32_t> dialects;
            if (const auto declared = graphObj.find("dialects"); declared != graphObj.end())
            {
                for (const auto& [name, entry] : declared->second.asObject("graph.dialects"))
                {
                    const auto supported = wolvrix::lib::grh::dialectVersion(name);
                    const auto version = entry.asInt("dialect version");
                    if (!supported || (version != *supported && !(name == "grh" && (version == 2 || version == 3))))
                        throw std::runtime_error("Unsupported GRH dialect/version: " + name);
                    dialects.emplace(name, static_cast<uint32_t>(version));
                }
            }
            if (!dialects.contains("grh"))
                throw std::runtime_error("GRH JSON v5 requires its dialect version");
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
                for (const auto& [key, entry] : metadata->second.asObject("graph.metadata"))
                    graph.setMetadata(key, parseAttributeValue(entry));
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
            std::unordered_map<uint32_t, ValueId> valueIds;
            std::unordered_map<uint32_t, OperationId> operationIds;
            std::unordered_map<OperationId, uint32_t, wolvrix::lib::grh::OperationIdHash> operationLocalIds;
            std::vector<OperationId> semanticPortMapOperations;
            valueIds.reserve(valuesArray.size() * 2 + 1);
            operationIds.reserve(opReserve * 2 + 1);
            operationLocalIds.reserve(opReserve * 2 + 1);
            const auto parseLocalId = [&](const JsonValue &entry, std::string_view context) -> uint32_t {
                const int64_t id = entry.asInt(context);
                if (id <= 0 || static_cast<uint64_t>(id) > std::numeric_limits<uint32_t>::max())
                    throw std::runtime_error(std::string(context) + ": expected positive 32-bit ID");
                return static_cast<uint32_t>(id);
            };
            const auto parseValueRef = [&](const JsonValue &entry, std::string_view context) -> ValueId {
                const uint32_t id = parseLocalId(entry, context);
                const auto it = valueIds.find(id);
                if (it == valueIds.end())
                    throw std::runtime_error(std::string(context) + ": unknown value ID " + std::to_string(id));
                return it->second;
            };
            const auto parseOperationRef = [&](const JsonValue &entry, std::string_view context) -> OperationId {
                const uint32_t id = parseLocalId(entry, context);
                const auto it = operationIds.find(id);
                if (it == operationIds.end())
                    throw std::runtime_error(std::string(context) + ": unknown operation ID " + std::to_string(id));
                return it->second;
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
            for (const auto &valueEntry : valuesArray)
            {
                const auto &valueObj = valueEntry.asObject("value");
                const auto symIt = valueObj.find("sym");
                const auto idIt = valueObj.find("id");
                const auto widthIt = valueObj.find("w");
                const auto signIt = valueObj.find("sgn");
                const auto inIt = valueObj.find("in");
                const auto outIt = valueObj.find("out");
                if (idIt == valueObj.end() || widthIt == valueObj.end() || signIt == valueObj.end() ||
                    inIt == valueObj.end() || outIt == valueObj.end())
                {
                    throw std::runtime_error("Value entry missing required fields");
                }
                if (valueObj.find("tmp") != valueObj.end())
                    throw std::runtime_error("GRH JSON v5 value must not contain tmp marker");

                std::string symbol;
                if (symIt != valueObj.end())
                {
                    symbol = symIt->second.asString("value.sym");
                    if (symbol.empty())
                        throw std::runtime_error("Value symbol is empty");
                }
                int64_t width = widthIt->second.asInt("value.w");
                if (width < std::numeric_limits<int32_t>::min() || width > std::numeric_limits<int32_t>::max())
                    throw std::runtime_error("Value width exceeds int32 capacity");
                bool isSigned = signIt->second.asBool("value.sgn");
                auto domain = wolvrix::lib::grh::LogicDomain::FourState;
                if (const auto entry = valueObj.find("domain"); entry != valueObj.end())
                {
                    const auto parsed = wolvrix::lib::grh::parseLogicDomain(entry->second.asString("value.domain"));
                    if (!parsed) throw std::runtime_error("Unknown value domain");
                    domain = *parsed;
                }
                else throw std::runtime_error("GRH JSON v5 value is missing domain");
                wolvrix::lib::grh::ValueType valueType = wolvrix::lib::grh::ValueType::Logic;
                if (auto typeIt = valueObj.find("type"); typeIt != valueObj.end())
                {
                    const std::string &typeName = typeIt->second.asString("value.type");
                    if (auto parsed = wolvrix::lib::grh::parseValueType(typeName))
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
                const bool temporary = symIt == valueObj.end();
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
                if (auto shapeIt = valueObj.find("shape"); shapeIt != valueObj.end())
                {
                    for (const auto &dimEntry : shapeIt->second.asArray("value.shape"))
                    {
                        valueShape.push_back(dimEntry.asInt("value.shape[]"));
                    }
                }
                ValueId valueId = graph.createTemporaryValue(valueSym, static_cast<int32_t>(width), isSigned,
                                                              valueType, valueShape, domain);
                const uint32_t localId = parseLocalId(idIt->second, "value.id");
                if (!valueIds.emplace(localId, valueId).second)
                    throw std::runtime_error("Duplicate value ID: " + std::to_string(localId));
                if (timingEnabled)
                {
                    const auto now = TimingClock::now();
                    valuesCreateMs += toMillis(now - valueCreateStart);
                }

                bool isInput = inIt->second.asBool("value.in");
                bool isOutput = outIt->second.asBool("value.out");
                bool isInout = false;
                if (auto inoutIt = valueObj.find("inout"); inoutIt != valueObj.end())
                {
                    isInout = inoutIt->second.asBool("value.inout");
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

                if (auto dbgIt = valueObj.find("loc"); dbgIt != valueObj.end())
                {
                    TimingClock::time_point valueLocStart;
                    if (timingEnabled)
                    {
                        valueLocStart = TimingClock::now();
                    }
                    if (auto loc = parseSrcLoc(dbgIt->second, "value.loc"))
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
                if (valueObj.contains("semanticIds"))
                    throw std::runtime_error("GRH JSON v5 stores memberships in semanticTree Nodes, not value semanticIds");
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
                for (const auto &opEntry : *opsArray)
                {
                    const auto &opObj = opEntry.asObject("operation");
                    auto kindIt = opObj.find("kind");
                    if (kindIt == opObj.end())
                    {
                        throw std::runtime_error("Operation missing kind");
                    }
                    const auto& kindName = kindIt->second.asString("operation.kind");
                    const bool legacyArrayUpdate = kindName == "kArrayUpdate" && dialects.at("grh") == 3;
                    auto kind = legacyArrayUpdate ? std::optional{OperationKind::kCombArrayUpdate} : parseOperationKind(kindName);
                    if (!kind)
                    {
                        const std::string& name = kindIt->second.asString("operation.kind");
                        if (name == "kAssignAs")
                            throw std::runtime_error("kAssignAs was removed; regenerate the checkpoint from SV");
                        throw std::runtime_error("Unknown operation kind: " + name);
                    }

                    const auto* descriptor = wolvrix::lib::grh::findOpDescriptor(*kind);
                    if (descriptor->dialect == "grh" && descriptor->version > dialects.at("grh") && !legacyArrayUpdate)
                        throw std::runtime_error("Operation requires newer GRH dialect version: " +
                                                 std::string(descriptor->name));
                    if (descriptor->dialect != "grh" && !dialects.contains(std::string(descriptor->dialect)))
                        throw std::runtime_error("Dialect operation requires an explicit format/dialect version");

                    auto symIt = opObj.find("sym");
                    const auto idIt = opObj.find("id");
                    if (idIt == opObj.end()) throw std::runtime_error("Operation entry missing id");
                    if (opObj.find("tmp") != opObj.end())
                        throw std::runtime_error("GRH JSON v5 operation must not contain tmp marker");

                    std::string opSymbol;
                    if (symIt != opObj.end())
                    {
                        opSymbol = symIt->second.asString("operation.sym");
                        if (opSymbol.empty())
                            throw std::runtime_error("Operation symbol is empty");
                    }
                    TimingClock::time_point opSymbolStart;
                    if (timingEnabled)
                    {
                        opSymbolStart = TimingClock::now();
                    }
                    const bool temporary = symIt == opObj.end();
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
                    const uint32_t localId = parseLocalId(idIt->second, "operation.id");
                    if (!operationIds.emplace(localId, opId).second)
                        throw std::runtime_error("Duplicate operation ID: " + std::to_string(localId));
                    operationLocalIds.emplace(opId, localId);
                    if (timingEnabled)
                    {
                        const auto now = TimingClock::now();
                        opsCreateMs += toMillis(now - opCreateStart);
                    }

                    const JsonValue::Array *inputsArray = nullptr;
                    if (auto inIt = opObj.find("in"); inIt != opObj.end())
                    {
                        inputsArray = &inIt->second.asArray("operation.in");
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
                    if (auto outIt = opObj.find("out"); outIt != opObj.end())
                    {
                        outputsArray = &outIt->second.asArray("operation.out");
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

                    if (opObj.contains("semanticIds"))
                        throw std::runtime_error("GRH JSON v5 stores memberships in semanticTree Nodes, not operation semanticIds");

                    if (auto attrsIt = opObj.find("attrs"); attrsIt != opObj.end())
                    {
                        TimingClock::time_point opAttrsStart;
                        if (timingEnabled)
                        {
                            opAttrsStart = TimingClock::now();
                        }
                        const auto &attrsObj = attrsIt->second.asObject("operation.attrs");
                        if (attrsObj.contains("semanticPortNames") || attrsObj.contains("semanticPortNodes"))
                            semanticPortMapOperations.push_back(opId);
                        graph.reserveOpAttrCapacity(opId, attrsObj.size());
                        for (const auto &[attrName, attrValue] : attrsObj)
                        {
                            graph.setAttr(opId, attrName, parseAttributeValue(attrValue));
                            ++opsAttrCount;
                        }
                        if (timingEnabled)
                        {
                            const auto now = TimingClock::now();
                            opsAttrsMs += toMillis(now - opAttrsStart);
                        }
                    }

                    if (auto dbgIt = opObj.find("loc"); dbgIt != opObj.end())
                    {
                        TimingClock::time_point opLocStart;
                        if (timingEnabled)
                        {
                            opLocStart = TimingClock::now();
                        }
                        if (auto loc = parseSrcLoc(dbgIt->second, "operation.loc"))
                        {
                            graph.setOpSrcLoc(opId, std::move(*loc));
                        }
                        if (timingEnabled)
                        {
                            const auto now = TimingClock::now();
                            opsLocMs += toMillis(now - opLocStart);
                        }
                    }
                    if (*kind == OperationKind::kCombArrayUpdate) {
                        const auto problem = wolvrix::lib::grh::verifyOpDescriptor(graph, opId);
                        if (!problem.empty()) throw std::runtime_error("Invalid kCombArrayUpdate: " + problem);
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
                    wolvrix::lib::grh::SemanticId node;
                    uint32_t next;
                };
                std::vector<uint32_t> operationHeads(opsCount + 1), valueHeads(valuesCount + 1);
                std::vector<Membership> memberships(1);
                const auto append = [&](auto &heads, uint32_t index, wolvrix::lib::grh::SemanticId node) {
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
                std::vector<wolvrix::lib::grh::SemanticId> ids;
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
                        wolvrix::lib::grh::SemanticBoundaryUse use;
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

            const auto validatePortMap = [&](const std::optional<AttributeValue> &names,
                                             const std::optional<AttributeValue> &nodes,
                                             std::string_view context, OperationId instance = {}) {
                if (!names && !nodes) return;
                const std::string label(context);
                if (!names || !nodes) throw std::runtime_error(label + ": missing names or Nodes");
                const auto *portNames = std::get_if<std::vector<std::string>>(&*names);
                const auto *portNodes = std::get_if<std::vector<int64_t>>(&*nodes);
                if (!portNames || !portNodes || portNames->size() != portNodes->size())
                    throw std::runtime_error(label + ": expected equally sized string[] and int[]");
                const auto *tree = graph.semanticTree();
                if (!tree) throw std::runtime_error(label + ": no SemanticTree");
                std::unordered_set<std::string_view> seen;
                std::unordered_set<wolvrix::lib::grh::SemanticId> owners;
                if (instance) {
                    const auto kind = graph.opKind(instance);
                    if (kind != OperationKind::kInstance && kind != OperationKind::kBlackbox)
                        throw std::runtime_error(label + ": port map belongs to a non-instance/blackbox operation");
                    const auto ids = graph.opSemanticIds(instance);
                    owners.insert(ids.begin(), ids.end());
                }
                for (std::size_t i = 0; i < portNames->size(); ++i) {
                    const auto &name = (*portNames)[i];
                    if (name.empty() || !seen.insert(name).second)
                        throw std::runtime_error(label + ": empty or duplicate port name");
                    const auto id = (*portNodes)[i];
                    if (id <= 0 || static_cast<uint64_t>(id) > std::numeric_limits<wolvrix::lib::grh::SemanticId>::max() ||
                        !tree->contains(static_cast<wolvrix::lib::grh::SemanticId>(id)))
                        throw std::runtime_error(label + ": invalid Node ID");
                    if (instance && !owners.contains(static_cast<wolvrix::lib::grh::SemanticId>(id)))
                        throw std::runtime_error(label + ": Node is not an instance operation member");
                }
            };
            validatePortMap(graph.metadata("firrtl.semanticPortNames"), graph.metadata("firrtl.semanticPortNodes"),
                            "graph formal semantic port map");
            for (const auto op : semanticPortMapOperations) {
                const auto operation = graph.getOperation(op);
                validatePortMap(operation.attr("semanticPortNames"), operation.attr("semanticPortNodes"),
                                "instance actual semantic port map", op);
            }

            // v5 keeps def/use lists as redundant, checkable topology facts.
            // Operation edges are authoritative for rebuilding the graph.
            {
                for (const auto &valueEntry : valuesArray)
                {
                    const auto &valueObj = valueEntry.asObject("value");
                    const uint32_t valueLocalId = parseLocalId(valueObj.at("id"), "value.id");
                    const auto valueIt = valueIds.find(valueLocalId);
                    if (valueIt == valueIds.end())
                        throw std::runtime_error("Value ID table is incomplete");
                    const ValueId valueId = valueIt->second;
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
                    std::vector<std::pair<uint32_t, std::size_t>> encodedUsers;
                    if (usersIt != valueObj.end())
                    {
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
                            const auto operationLocalIt = operationLocalIds.find(operation);
                            if (operationLocalIt == operationLocalIds.end())
                                throw std::runtime_error("Value user operation is missing from the local ID table");
                            encodedUsers.emplace_back(operationLocalIt->second, static_cast<std::size_t>(idx));
                        }
                    }
                    std::vector<std::pair<uint32_t, std::size_t>> actualUsers;
                    for (const auto &user : graph.valueUsers(valueId))
                    {
                        const auto operationLocalIt = operationLocalIds.find(user.operation);
                        if (operationLocalIt == operationLocalIds.end())
                            throw std::runtime_error("Graph user operation is missing from the local ID table");
                        actualUsers.emplace_back(operationLocalIt->second, user.operandIndex);
                    }
                    auto sortUsers = [](auto &users) {
                        std::sort(users.begin(), users.end(), [](const auto &lhs, const auto &rhs) {
                            if (lhs.first != rhs.first) return lhs.first < rhs.first;
                            return lhs.second < rhs.second;
                        });
                    };
                    sortUsers(encodedUsers);
                    sortUsers(actualUsers);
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
                wolvrix::lib::grh::Graph *graph = design.findGraph(target);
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

    wolvrix::lib::grh::Design LoadJson::load(std::string_view json)
    {
        return loadDesignJson([&] { return parseJson(json); }, json.size());
    }

    wolvrix::lib::grh::Design LoadJson::loadFile(const std::filesystem::path &path)
    {
        auto file = std::make_shared<JsonFileInput>(path);
        return loadDesignJson([&] { return JsonFileParser(file).parse(); }, file->size());
    }

} // namespace wolvrix::lib::load

namespace wolvrix::lib::grh
{

    Design Design::fromJsonString(std::string_view json)
    {
        wolvrix::lib::load::LoadJson loader;
        return loader.load(json);
    }

} // namespace wolvrix::lib::grh
