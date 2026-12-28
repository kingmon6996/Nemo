// Copyright 2026 Pravanjan Roy (kingmon6996)
// SPDX-License-Identifier: Apache-2.0

#include "nemo/types/type_cast.hpp"
#include "nemo/types/array.hpp"
#include "nemo/types/dict.hpp"
#include <string>
#include <string_view>
#include <stdexcept>
#include <limits>
#include <cmath>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <optional>

namespace nemo::types {

namespace {

std::int32_t civil_date_to_days_since_epoch(int year, int month, int day) {
    year -= month <= 2;
    const std::int32_t era = (year >= 0 ? year : year - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(year - era * 400);
    const unsigned mp = static_cast<unsigned>(month + (month > 2 ? -3 : 9));
    const unsigned doy = (153 * mp + 2) / 5 + static_cast<unsigned>(day - 1);
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    const std::int32_t days_since_1970 =
        era * 146097 + static_cast<std::int32_t>(doe) - 719468;
    return days_since_1970 - 10957;
}

bool parse_iso_date(const std::string& str, int& year, int& month, int& day) {
    if (str.size() < 10 ||
        str[4] != '-' || str[7] != '-' ||
        !std::isdigit(static_cast<unsigned char>(str[0])) ||
        !std::isdigit(static_cast<unsigned char>(str[1])) ||
        !std::isdigit(static_cast<unsigned char>(str[2])) ||
        !std::isdigit(static_cast<unsigned char>(str[3])) ||
        !std::isdigit(static_cast<unsigned char>(str[5])) ||
        !std::isdigit(static_cast<unsigned char>(str[6])) ||
        !std::isdigit(static_cast<unsigned char>(str[8])) ||
        !std::isdigit(static_cast<unsigned char>(str[9]))) {
        return false;
    }
    year = (str[0]-'0')*1000 + (str[1]-'0')*100 + (str[2]-'0')*10 + (str[3]-'0');
    month = (str[5]-'0')*10 + (str[6]-'0');
    day = (str[8]-'0')*10 + (str[9]-'0');
    return month >= 1 && month <= 12 && day >= 1 && day <= 31;
}

bool parse_time(const std::string& str, std::size_t offset, std::int64_t& micros) {
    if (str.size() < offset + 8 ||
        str[offset + 2] != ':' || str[offset + 5] != ':') {
        return false;
    }
    if (!std::isdigit(static_cast<unsigned char>(str[offset])) ||
        !std::isdigit(static_cast<unsigned char>(str[offset + 1])) ||
        !std::isdigit(static_cast<unsigned char>(str[offset + 3])) ||
        !std::isdigit(static_cast<unsigned char>(str[offset + 4])) ||
        !std::isdigit(static_cast<unsigned char>(str[offset + 6])) ||
        !std::isdigit(static_cast<unsigned char>(str[offset + 7]))) {
        return false;
    }
    const int hour = (str[offset]-'0')*10 + (str[offset+1]-'0');
    const int minute = (str[offset+3]-'0')*10 + (str[offset+4]-'0');
    const int second = (str[offset+6]-'0')*10 + (str[offset+7]-'0');
    if (hour > 23 || minute > 59 || second > 59) return false;

    std::int64_t fraction = 0;
    std::size_t pos = offset + 8;
    if (pos < str.size() && str[pos] == '.') {
        ++pos;
        std::int64_t scale = 100000;
        while (pos < str.size() && std::isdigit(static_cast<unsigned char>(str[pos])) && scale >= 1) {
            fraction += (str[pos]-'0') * scale;
            scale /= 10;
            ++pos;
        }
    }
    micros = (static_cast<std::int64_t>(hour) * 3600 +
              static_cast<std::int64_t>(minute) * 60 +
              static_cast<std::int64_t>(second)) * 1000000 +
             fraction;
    return true;
}

Value json_node_to_value(const JsonNode& node) {
    switch (node.type()) {
        case JsonNode::Type::Null: return Value();
        case JsonNode::Type::Boolean: return Value(node.get_boolean());
        case JsonNode::Type::Number: return Value(node.get_number());
        case JsonNode::Type::String: return Value(node.get_string(), TypeID::Text);
        case JsonNode::Type::Array: {
            Array array(TypeID::Invalid);
            for (const auto& item : node.get_array()) {
                array.push_back(json_node_to_value(item));
            }
            return Value(std::move(array));
        }
        case JsonNode::Type::Object: {
            Dict dict;
            for (const auto& [key, item] : node.get_object()) {
                dict.set(key, json_node_to_value(item));
            }
            return Value(std::move(dict));
        }
    }
    return Value();
}

struct JsonTextParser {
    std::string_view input;
    std::size_t pos = 0;

    void skip_ws() noexcept {
        while (pos < input.size() && std::isspace(static_cast<unsigned char>(input[pos]))) {
            ++pos;
        }
    }

    std::optional<std::string> parse_string() {
        if (pos >= input.size() || input[pos] != '"') return std::nullopt;
        ++pos;
        std::string out;
        while (pos < input.size()) {
            const char c = input[pos++];
            if (c == '"') return out;
            if (c == '\\') {
                if (pos >= input.size()) return std::nullopt;
                const char esc = input[pos++];
                switch (esc) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        if (pos + 4 > input.size()) return std::nullopt;
                        unsigned int cp = 0;
                        for (int i = 0; i < 4; ++i) {
                            const char h = input[pos++];
                            cp <<= 4;
                            if (h >= '0' && h <= '9') cp |= static_cast<unsigned int>(h - '0');
                            else if (h >= 'a' && h <= 'f') cp |= static_cast<unsigned int>(10 + h - 'a');
                            else if (h >= 'A' && h <= 'F') cp |= static_cast<unsigned int>(10 + h - 'A');
                            else return std::nullopt;
                        }
                        if (cp <= 0x7F) {
                            out.push_back(static_cast<char>(cp));
                        } else if (cp <= 0x7FF) {
                            out.push_back(static_cast<char>(0xC0 | ((cp >> 6) & 0x1F)));
                            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                        } else {
                            out.push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
                            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                        }
                        break;
                    }
                    default: out.push_back(esc); break;
                }
            } else {
                out.push_back(c);
            }
        }
        return std::nullopt;
    }

    std::optional<JsonNode> parse_value(int depth = 0) {
        if (depth > 64) return std::nullopt;
        skip_ws();
        if (pos >= input.size()) return std::nullopt;
        const char c = input[pos];
        if (c == '"') {
            auto s = parse_string();
            if (!s) return std::nullopt;
            return JsonNode(std::move(*s));
        }
        if (c == '{') {
            ++pos;
            std::map<std::string, JsonNode> obj;
            skip_ws();
            if (pos < input.size() && input[pos] == '}') {
                ++pos;
                return JsonNode(std::move(obj));
            }
            while (pos < input.size()) {
                skip_ws();
                auto key = parse_string();
                if (!key) return std::nullopt;
                skip_ws();
                if (pos >= input.size() || input[pos] != ':') return std::nullopt;
                ++pos;
                auto val = parse_value(depth + 1);
                if (!val) return std::nullopt;
                obj.emplace(std::move(*key), std::move(*val));
                skip_ws();
                if (pos >= input.size()) return std::nullopt;
                if (input[pos] == '}') {
                    ++pos;
                    return JsonNode(std::move(obj));
                }
                if (input[pos] != ',') return std::nullopt;
                ++pos;
            }
            return std::nullopt;
        }
        if (c == '[') {
            ++pos;
            std::vector<JsonNode> arr;
            skip_ws();
            if (pos < input.size() && input[pos] == ']') {
                ++pos;
                return JsonNode(std::move(arr));
            }
            while (pos < input.size()) {
                auto val = parse_value(depth + 1);
                if (!val) return std::nullopt;
                arr.push_back(std::move(*val));
                skip_ws();
                if (pos >= input.size()) return std::nullopt;
                if (input[pos] == ']') {
                    ++pos;
                    return JsonNode(std::move(arr));
                }
                if (input[pos] != ',') return std::nullopt;
                ++pos;
            }
            return std::nullopt;
        }
        if (input.substr(pos).starts_with("true")) {
            pos += 4;
            return JsonNode(true);
        }
        if (input.substr(pos).starts_with("false")) {
            pos += 5;
            return JsonNode(false);
        }
        if (input.substr(pos).starts_with("null")) {
            pos += 4;
            return JsonNode();
        }
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
            const std::size_t start = pos;
            while (pos < input.size()) {
                const char nc = input[pos];
                if (std::isdigit(static_cast<unsigned char>(nc)) || nc == '-' || nc == '+' ||
                    nc == '.' || nc == 'e' || nc == 'E') {
                    ++pos;
                } else {
                    break;
                }
            }
            std::string num_str(input.substr(start, pos - start));
            char* end_ptr = nullptr;
            const double val = std::strtod(num_str.c_str(), &end_ptr);
            if (end_ptr != num_str.c_str() + num_str.size()) return std::nullopt;
            return JsonNode(val);
        }
        return std::nullopt;
    }
};

std::optional<JsonNode> parse_json_node_text(std::string_view sv) {
    JsonTextParser parser{sv, 0};
    auto node = parser.parse_value();
    if (!node) return std::nullopt;
    parser.skip_ws();
    if (parser.pos != parser.input.size()) return std::nullopt;
    return node;
}

}

std::optional<Value> TypeCast::cast(const Value& value, TypeID target_type) {
    if (value.is_null()) {
        return Value(target_type);
    }
    
    if (value.type() == target_type) {
        return value;
    }
    
    // Simplistic casting logic for V1.
    // Real engines have large conversion matrices.
    
    // Numeric -> Numeric
    if (target_type == TypeID::BigInt) {
        if (value.type() == TypeID::Integer) return Value(static_cast<std::int64_t>(value.get<std::int32_t>()));
        if (value.type() == TypeID::SmallInt) return Value(static_cast<std::int64_t>(value.get<std::int16_t>()));
        if (value.type() == TypeID::Double) return Value(static_cast<std::int64_t>(value.get<double>()));
    }
    
    if (target_type == TypeID::Integer) {
        if (value.type() == TypeID::BigInt) {
            auto v = value.get<std::int64_t>();
            if (v > std::numeric_limits<std::int32_t>::max() || v < std::numeric_limits<std::int32_t>::min()) return std::nullopt; // Overflow
            return Value(static_cast<std::int32_t>(v));
        }
        if (value.type() == TypeID::SmallInt) {
            return Value(static_cast<std::int32_t>(value.get<std::int16_t>()));
        }
    }

    if (target_type == TypeID::SmallInt) {
        if (value.type() == TypeID::BigInt) {
            auto v = value.get<std::int64_t>();
            if (v > std::numeric_limits<std::int16_t>::max() || v < std::numeric_limits<std::int16_t>::min()) return std::nullopt;
            return Value(static_cast<std::int16_t>(v));
        }
        if (value.type() == TypeID::Integer) {
            auto v = value.get<std::int32_t>();
            if (v > std::numeric_limits<std::int16_t>::max() || v < std::numeric_limits<std::int16_t>::min()) return std::nullopt;
            return Value(static_cast<std::int16_t>(v));
        }
    }
    
    if (target_type == TypeID::Double) {
        if (value.type() == TypeID::Integer) return Value(static_cast<double>(value.get<std::int32_t>()));
        if (value.type() == TypeID::BigInt) return Value(static_cast<double>(value.get<std::int64_t>()));
        if (value.type() == TypeID::SmallInt) return Value(static_cast<double>(value.get<std::int16_t>()));
        if (value.type() == TypeID::Real) return Value(static_cast<double>(value.get<float>()));
    }

    if (target_type == TypeID::Decimal) {
        if (value.type() == TypeID::Double) {
            const double numeric = value.get<double>();
            const std::string text = [numeric]() {
                char buffer[64];
                std::snprintf(buffer, sizeof(buffer), "%.12f", numeric);
                return std::string(buffer);
            }();
            std::string normalized = text;
            while (normalized.size() > 1 &&
                   normalized.back() == '0') {
                normalized.pop_back();
            }
            if (!normalized.empty() && normalized.back() == '.') {
                normalized.pop_back();
            }
            const size_t dot = normalized.find('.');
            if (dot == std::string::npos) {
                return Value(Decimal(std::stoll(normalized)));
            }
            std::string digits = normalized.substr(0, dot) + normalized.substr(dot + 1);
            const std::uint8_t scale =
                static_cast<std::uint8_t>(normalized.size() - dot - 1);
            return Value(Decimal(std::stoll(digits), scale));
        }
        if (value.type() == TypeID::Real) {
            return cast(Value(static_cast<double>(value.get<float>())), target_type);
        }
        if (value.type() == TypeID::Integer) {
            return Value(Decimal(static_cast<std::int64_t>(value.get<std::int32_t>())));
        }
        if (value.type() == TypeID::SmallInt) {
            return Value(Decimal(static_cast<std::int64_t>(value.get<std::int16_t>())));
        }
        if (value.type() == TypeID::BigInt) {
            return Value(Decimal(value.get<std::int64_t>()));
        }
    }

    if (target_type == TypeID::Real) {
        if (value.type() == TypeID::Integer) return Value(static_cast<float>(value.get<std::int32_t>()));
        if (value.type() == TypeID::BigInt) return Value(static_cast<float>(value.get<std::int64_t>()));
        if (value.type() == TypeID::SmallInt) return Value(static_cast<float>(value.get<std::int16_t>()));
        if (value.type() == TypeID::Double) return Value(static_cast<float>(value.get<double>()));
    }
    
    // String parsing
    if (value.type() == TypeID::Text || value.type() == TypeID::VarChar || value.type() == TypeID::Char) {
        const auto& str = value.get<std::string>();
        try {
            if (target_type == TypeID::Integer) return Value(static_cast<std::int32_t>(std::stoi(str)));
            if (target_type == TypeID::SmallInt) {
                const int parsed = std::stoi(str);
                if (parsed < std::numeric_limits<std::int16_t>::min() ||
                    parsed > std::numeric_limits<std::int16_t>::max()) return std::nullopt;
                return Value(static_cast<std::int16_t>(parsed));
            }
            if (target_type == TypeID::BigInt) return Value(static_cast<std::int64_t>(std::stoll(str)));
            if (target_type == TypeID::Double) return Value(std::stod(str));
            if (target_type == TypeID::Real) return Value(static_cast<float>(std::stof(str)));
            if (target_type == TypeID::UUID) {
                auto u = UUID::from_string(str);
                if (u) return Value(*u);
                return std::nullopt;
            }
            if (target_type == TypeID::Decimal) {
                const size_t dot = str.find('.');
                if (dot == std::string::npos) {
                    return Value(Decimal(std::stoll(str)));
                }
                std::string digits = str.substr(0, dot) + str.substr(dot + 1);
                std::uint8_t scale =
                    static_cast<std::uint8_t>(str.size() - dot - 1);
                return Value(Decimal(std::stoll(digits), scale));
            }
            if (target_type == TypeID::Bytea) {
                std::vector<std::uint8_t> bytes;
                size_t pos = (str.size() >= 2 && str[0] == '\\' && str[1] == 'x') ? 2 : 0;
                auto hex_value = [](char c) -> int {
                    if (c >= '0' && c <= '9') return c - '0';
                    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                    return -1;
                };
                while (pos + 1 < str.size()) {
                    int hi = hex_value(str[pos]);
                    int lo = hex_value(str[pos + 1]);
                    if (hi < 0 || lo < 0) break;
                    bytes.push_back(static_cast<std::uint8_t>((hi << 4) | lo));
                    pos += 2;
                }
                return Value(std::move(bytes));
            }
            if (target_type == TypeID::Interval) {
                return Value(Interval(0, str.find("day") != std::string::npos ? 1 : 0,
                                      0));
            }
            if (target_type == TypeID::Date) {
                int year = 0, month = 0, day = 0;
                if (!parse_iso_date(str, year, month, day)) return std::nullopt;
                return Value(Date(civil_date_to_days_since_epoch(year, month, day)));
            }
            if (target_type == TypeID::Time) {
                std::int64_t micros = 0;
                if (!parse_time(str, 0, micros)) return std::nullopt;
                return Value(Time(micros));
            }
            if (target_type == TypeID::Timestamp ||
                target_type == TypeID::TimestampTZ) {
                int year = 0, month = 0, day = 0;
                if (!parse_iso_date(str, year, month, day)) return std::nullopt;
                std::size_t time_offset = 10;
                if (str.size() > time_offset &&
                    (str[time_offset] == 'T' || str[time_offset] == ' ')) {
                    ++time_offset;
                }
                std::int64_t micros = 0;
                if (!parse_time(str, time_offset, micros)) return std::nullopt;
                const std::int64_t days =
                    civil_date_to_days_since_epoch(year, month, day);
                return Value(Timestamp(days * 86400000000LL + micros),
                             target_type == TypeID::TimestampTZ);
            }
        } catch (...) {
            return std::nullopt; // Parse failure
        }
    }
    
    // Boolean conversions
    if (target_type == TypeID::Boolean) {
        if (value.type() == TypeID::Integer) return Value(value.get<std::int32_t>() != 0);
        if (value.type() == TypeID::BigInt) return Value(value.get<std::int64_t>() != 0);
        if (value.type() == TypeID::SmallInt) return Value(value.get<std::int16_t>() != 0);
        if (value.type() == TypeID::Text || value.type() == TypeID::VarChar || value.type() == TypeID::Char) {
            std::string s = value.get<std::string>();
            for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (s == "true" || s == "t" || s == "1" || s == "yes") return Value(true);
            if (s == "false" || s == "f" || s == "0" || s == "no") return Value(false);
            return std::nullopt;
        }
    }
    if (value.type() == TypeID::Boolean) {
        bool b = value.get<bool>();
        if (target_type == TypeID::Integer) return Value(static_cast<std::int32_t>(b ? 1 : 0));
        if (target_type == TypeID::BigInt) return Value(static_cast<std::int64_t>(b ? 1 : 0));
        if (target_type == TypeID::SmallInt) return Value(static_cast<std::int16_t>(b ? 1 : 0));
        if (target_type == TypeID::Text || target_type == TypeID::VarChar || target_type == TypeID::Char) {
            return Value(b ? "true" : "false", target_type);
        }
    }

    // JSON <-> JSONB
    if ((target_type == TypeID::JSON || target_type == TypeID::JSONB) &&
        (value.type() == TypeID::JSON || value.type() == TypeID::JSONB ||
         value.type() == TypeID::Text || value.type() == TypeID::VarChar)) {
        if (target_type == TypeID::JSON) {
            return Value(Json::parse(value.to_string()));
        }
        return Value(value.to_string(), TypeID::JSONB);
    }

    if (target_type == TypeID::DICT &&
        (value.type() == TypeID::Text || value.type() == TypeID::VarChar || value.type() == TypeID::Char)) {
        const auto parsed = parse_json_node_text(value.to_string());
        if (parsed && parsed->type() == JsonNode::Type::Object) {
            return json_node_to_value(*parsed);
        }
    }

    if (target_type == TypeID::Array &&
        (value.type() == TypeID::Text || value.type() == TypeID::VarChar || value.type() == TypeID::Char)) {
        const auto parsed = parse_json_node_text(value.to_string());
        if (parsed && parsed->type() == JsonNode::Type::Array) {
            return json_node_to_value(*parsed);
        }
    }

    // Cast to String
    if (target_type == TypeID::Text || target_type == TypeID::VarChar || target_type == TypeID::Char) {
        return Value(value.to_string(), target_type);
    }

    // String parsing to domain types
    if (value.type() == TypeID::Text || value.type() == TypeID::VarChar || value.type() == TypeID::Char) {
        const auto& str = value.get<std::string>();
        try {
            if (target_type == TypeID::Integer) return Value(static_cast<std::int32_t>(std::stoi(str)));
            if (target_type == TypeID::BigInt) return Value(static_cast<std::int64_t>(std::stoll(str)));
            if (target_type == TypeID::SmallInt) return Value(static_cast<std::int16_t>(std::stoi(str)));
            if (target_type == TypeID::Double) return Value(std::stod(str));
            if (target_type == TypeID::Real) return Value(static_cast<float>(std::stof(str)));
            if (target_type == TypeID::UUID) {
                auto u = UUID::from_string(str);
                if (u) return Value(*u);
                return std::nullopt;
            }
            if (target_type == TypeID::Inet || target_type == TypeID::Cidr || target_type == TypeID::MacAddr ||
                target_type == TypeID::Bit || target_type == TypeID::VarBit || target_type == TypeID::Range) {
                return Value(str, target_type);
            }
            if (target_type == TypeID::Enum) {
                return Value(0, str);
            }
        } catch (...) {
            return std::nullopt; // Parse failure
        }
    }
    
    return std::nullopt;
}

} // namespace nemo::types
