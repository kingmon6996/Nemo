// Copyright 2026 Pravanjan Roy (kingmon6996)
// SPDX-License-Identifier: Apache-2.0

#include "nemo/types/type_serializer.hpp"
#include "nemo/types/array.hpp"
#include "nemo/types/dict.hpp"
#include <algorithm>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <bit>

namespace nemo::types {

namespace {

template <typename T>
void write_le(std::vector<std::uint8_t>& buf, T val) {
    // Basic little endian writer
    // C++20 has std::endian
    if constexpr (std::endian::native == std::endian::big) {
        // Swap bytes if native is big endian
        auto* p = reinterpret_cast<std::uint8_t*>(&val);
        for (std::size_t i = 0; i < sizeof(T) / 2; ++i) {
            std::swap(p[i], p[sizeof(T) - 1 - i]);
        }
    }
    
    auto* p = reinterpret_cast<const std::uint8_t*>(&val);
    buf.insert(buf.end(), p, p + sizeof(T));
}

template <typename T>
T read_le(const std::uint8_t* ptr) {
    T val;
    std::memcpy(&val, ptr, sizeof(T));
    if constexpr (std::endian::native == std::endian::big) {
        auto* p = reinterpret_cast<std::uint8_t*>(&val);
        for (std::size_t i = 0; i < sizeof(T) / 2; ++i) {
            std::swap(p[i], p[sizeof(T) - 1 - i]);
        }
    }
    return val;
}

void write_json_node(std::vector<std::uint8_t>& bytes, const JsonNode& node) {
    bytes.push_back(static_cast<std::uint8_t>(node.type()));
    switch (node.type()) {
        case JsonNode::Type::Null:
            break;
        case JsonNode::Type::Boolean:
            bytes.push_back(node.get_boolean() ? 1 : 0);
            break;
        case JsonNode::Type::Number:
            write_le(bytes, node.get_number());
            break;
        case JsonNode::Type::String: {
            const auto& string = node.get_string();
            if (string.size() > std::numeric_limits<std::uint32_t>::max()) {
                throw std::length_error("JSON string exceeds serialization limit");
            }
            write_le<std::uint32_t>(bytes, static_cast<std::uint32_t>(string.size()));
            bytes.insert(bytes.end(), string.begin(), string.end());
            break;
        }
        case JsonNode::Type::Array: {
            const auto& array = node.get_array();
            if (array.size() > std::numeric_limits<std::uint32_t>::max()) {
                throw std::length_error("JSON array exceeds serialization limit");
            }
            write_le<std::uint32_t>(bytes, static_cast<std::uint32_t>(array.size()));
            for (const auto& item : array) write_json_node(bytes, item);
            break;
        }
        case JsonNode::Type::Object: {
            const auto& object = node.get_object();
            if (object.size() > std::numeric_limits<std::uint32_t>::max()) {
                throw std::length_error("JSON object exceeds serialization limit");
            }
            write_le<std::uint32_t>(bytes, static_cast<std::uint32_t>(object.size()));
            for (const auto& [key, value] : object) {
                if (key.size() > std::numeric_limits<std::uint32_t>::max()) {
                    throw std::length_error("JSON object key exceeds serialization limit");
                }
                write_le<std::uint32_t>(bytes, static_cast<std::uint32_t>(key.size()));
                bytes.insert(bytes.end(), key.begin(), key.end());
                write_json_node(bytes, value);
            }
            break;
        }
    }
}

std::string read_json_string(const std::uint8_t* bytes, std::size_t size,
                             std::size_t& offset) {
    if (offset + sizeof(std::uint32_t) > size) {
        throw std::runtime_error("Buffer too small for JSON string length");
    }
    const auto length = read_le<std::uint32_t>(bytes + offset);
    offset += sizeof(std::uint32_t);
    if (length > size - offset) throw std::runtime_error("Buffer too small for JSON string");
    std::string result(reinterpret_cast<const char*>(bytes + offset), length);
    offset += length;
    return result;
}

JsonNode read_json_node(const std::uint8_t* bytes, std::size_t size,
                        std::size_t& offset) {
    if (offset >= size) throw std::runtime_error("Buffer too small for JSON node");
    const auto type = static_cast<JsonNode::Type>(bytes[offset++]);
    switch (type) {
        case JsonNode::Type::Null:
            return JsonNode();
        case JsonNode::Type::Boolean:
            if (offset >= size) throw std::runtime_error("Buffer too small for JSON boolean");
            return JsonNode(bytes[offset++] != 0);
        case JsonNode::Type::Number:
            if (sizeof(double) > size - offset) {
                throw std::runtime_error("Buffer too small for JSON number");
            }
            {
                const auto number = read_le<double>(bytes + offset);
                offset += sizeof(double);
                return JsonNode(number);
            }
        case JsonNode::Type::String:
            return JsonNode(read_json_string(bytes, size, offset));
        case JsonNode::Type::Array: {
            if (sizeof(std::uint32_t) > size - offset) {
                throw std::runtime_error("Buffer too small for JSON array size");
            }
            const auto count = read_le<std::uint32_t>(bytes + offset);
            offset += sizeof(std::uint32_t);
            if (count > size - offset) throw std::runtime_error("Invalid JSON array size");
            std::vector<JsonNode> array;
            array.reserve(count);
            for (std::uint32_t i = 0; i < count; ++i) {
                array.push_back(read_json_node(bytes, size, offset));
            }
            return JsonNode(std::move(array));
        }
        case JsonNode::Type::Object: {
            if (sizeof(std::uint32_t) > size - offset) {
                throw std::runtime_error("Buffer too small for JSON object size");
            }
            const auto count = read_le<std::uint32_t>(bytes + offset);
            offset += sizeof(std::uint32_t);
            if (count > (size - offset) / (sizeof(std::uint32_t) + 1)) {
                throw std::runtime_error("Invalid JSON object size");
            }
            std::map<std::string, JsonNode> object;
            for (std::uint32_t i = 0; i < count; ++i) {
                auto key = read_json_string(bytes, size, offset);
                object.emplace(std::move(key), read_json_node(bytes, size, offset));
            }
            return JsonNode(std::move(object));
        }
    }
    throw std::runtime_error("Invalid JSON node type");
}

} // namespace

std::vector<std::uint8_t> TypeSerializer::serialize(const Value& value) {
    std::vector<std::uint8_t> res;
    if (value.is_null()) {
        return res; // Empty representation. Caller (record format) manages null bitmap.
    }
    
    switch (value.type()) {
        case TypeID::Boolean:
            res.push_back(value.get<bool>() ? 1 : 0);
            break;
        case TypeID::SmallInt:
            write_le(res, value.get<std::int16_t>());
            break;
        case TypeID::Integer:
            write_le(res, value.get<std::int32_t>());
            break;
        case TypeID::BigInt:
            write_le(res, value.get<std::int64_t>());
            break;
        case TypeID::Real:
            write_le(res, value.get<float>());
            break;
        case TypeID::Double:
            write_le(res, value.get<double>());
            break;
        case TypeID::Numeric: {
            const auto& dec = value.get<Decimal>();
            write_le(res, dec.coefficient());
            res.push_back(dec.scale());
            break;
        }
        case TypeID::Char:
        case TypeID::VarChar:
        case TypeID::Text: {
            const auto& str = value.get<std::string>();
            res.insert(res.end(), str.begin(), str.end());
            break;
        }
        case TypeID::Bytea: {
            const auto& b = value.get<std::vector<std::uint8_t>>();
            res.insert(res.end(), b.begin(), b.end());
            break;
        }
        case TypeID::Date:
            write_le(res, value.get<Date>().days());
            break;
        case TypeID::Time:
            write_le(res, value.get<Time>().microseconds());
            break;
        case TypeID::Timestamp:
        case TypeID::TimestampTZ:
            write_le(res, value.get<Timestamp>().microseconds());
            break;
        case TypeID::Interval: {
            const auto& iv = value.get<Interval>();
            write_le(res, iv.months());
            write_le(res, iv.days());
            write_le(res, iv.microseconds());
            break;
        }
        case TypeID::UUID: {
            const auto& u = value.get<UUID>();
            res.insert(res.end(), u.data().begin(), u.data().end());
            break;
        }
        case TypeID::JSON: {
            const auto& j = value.get<Json>();
            write_json_node(res, j.root());
            break;
        }
        case TypeID::Array: {
            const auto& arr = value.get<Array>();
            write_le<std::uint32_t>(res, static_cast<std::uint32_t>(arr.size()));
            write_le<std::uint16_t>(res, 0xffff);
            write_le<std::uint16_t>(res, static_cast<std::uint16_t>(arr.element_type()));
            for (std::size_t i = 0; i < arr.size(); ++i) {
                const auto& elem = arr.at(i);
                std::uint16_t tid = static_cast<std::uint16_t>(elem.type());
                write_le<std::uint16_t>(res, tid);
                auto elem_bytes = TypeSerializer::serialize(elem);
                write_le<std::uint32_t>(res, static_cast<std::uint32_t>(elem_bytes.size()));
                res.insert(res.end(), elem_bytes.begin(), elem_bytes.end());
            }
            break;
        }
        case TypeID::DICT: {
            const auto& dict = value.get<Dict>();
            std::vector<std::string> keys = dict.keys();
            std::sort(keys.begin(), keys.end()); // Canonical order
            
            write_le<std::uint32_t>(res, static_cast<std::uint32_t>(keys.size()));
            for (const auto& k : keys) {
                write_le<std::uint32_t>(res, static_cast<std::uint32_t>(k.size()));
                res.insert(res.end(), k.begin(), k.end());
                
                const auto& elem = *dict.get(k);
                std::uint16_t tid = static_cast<std::uint16_t>(elem.type());
                write_le<std::uint16_t>(res, tid);
                auto elem_bytes = TypeSerializer::serialize(elem);
                write_le<std::uint32_t>(res, static_cast<std::uint32_t>(elem_bytes.size()));
                res.insert(res.end(), elem_bytes.begin(), elem_bytes.end());
            }
            break;
        }
        case TypeID::JSONB: {
            std::string s = value.to_string();
            res.insert(res.end(), s.begin(), s.end());
            break;
        }
        case TypeID::Enum: {
            write_le<std::uint32_t>(res, value.enum_id());
            const auto& label = value.enum_label();
            write_le<std::uint32_t>(res, static_cast<std::uint32_t>(label.size()));
            res.insert(res.end(), label.begin(), label.end());
            break;
        }
        case TypeID::Bit:
        case TypeID::VarBit:
        case TypeID::Inet:
        case TypeID::Cidr:
        case TypeID::MacAddr:
        case TypeID::Range: {
            std::string s = value.to_string();
            res.insert(res.end(), s.begin(), s.end());
            break;
        }
        case TypeID::Null:
        case TypeID::Invalid:
            throw std::runtime_error("Serialization not fully implemented for this type in V1");
    }
    
    return res;
}

Value TypeSerializer::deserialize(const std::vector<std::uint8_t>& bytes, TypeID type) {
    // If bytes is empty, we must rely on the caller/record format. 
    // Here we assume if bytes are passed, it's not null.
    
    const std::uint8_t* ptr = bytes.data();
    std::size_t size = bytes.size();
    
    switch (type) {
        case TypeID::Boolean:
            if (size < 1) throw std::runtime_error("Buffer too small");
            return Value(ptr[0] != 0);
        case TypeID::SmallInt:
            if (size < 2) throw std::runtime_error("Buffer too small");
            return Value(read_le<std::int16_t>(ptr));
        case TypeID::Integer:
            if (size < 4) throw std::runtime_error("Buffer too small");
            return Value(read_le<std::int32_t>(ptr));
        case TypeID::BigInt:
            if (size < 8) throw std::runtime_error("Buffer too small");
            return Value(read_le<std::int64_t>(ptr));
        case TypeID::Real:
            if (size < 4) throw std::runtime_error("Buffer too small");
            return Value(read_le<float>(ptr));
        case TypeID::Double:
            if (size < 8) throw std::runtime_error("Buffer too small");
            return Value(read_le<double>(ptr));
        case TypeID::Numeric:
            if (size < 9) throw std::runtime_error("Buffer too small");
            return Value(Decimal(read_le<std::int64_t>(ptr), ptr[8]));
        case TypeID::Char:
        case TypeID::VarChar:
        case TypeID::Text:
            return Value(std::string(reinterpret_cast<const char*>(ptr), size), type);
        case TypeID::Bytea:
            return Value(std::vector<std::uint8_t>(ptr, ptr + size));
        case TypeID::Date:
            if (size < 4) throw std::runtime_error("Buffer too small");
            return Value(Date(read_le<std::int32_t>(ptr)));
        case TypeID::Time:
            if (size < 8) throw std::runtime_error("Buffer too small");
            return Value(Time(read_le<std::int64_t>(ptr)));
        case TypeID::Timestamp:
        case TypeID::TimestampTZ:
            if (size < 8) throw std::runtime_error("Buffer too small");
            return Value(Timestamp(read_le<std::int64_t>(ptr)),
                         type == TypeID::TimestampTZ);
        case TypeID::Interval:
            if (size < 16) throw std::runtime_error("Buffer too small");
            return Value(Interval(read_le<std::int32_t>(ptr), read_le<std::int32_t>(ptr+4), read_le<std::int64_t>(ptr+8)));
        case TypeID::UUID: {
            if (size < 16) throw std::runtime_error("Buffer too small");
            std::array<std::uint8_t, 16> arr;
            std::memcpy(arr.data(), ptr, 16);
            return Value(UUID(arr));
        }
        case TypeID::JSON:
            if (size == 0) throw std::runtime_error("Buffer too small for JSON");
            if (ptr[0] > static_cast<std::uint8_t>(JsonNode::Type::Object)) {
                return Value(Json::parse(std::string(reinterpret_cast<const char*>(ptr), size)));
            } else {
                std::size_t offset = 0;
                auto root = read_json_node(ptr, size, offset);
                if (offset != size) throw std::runtime_error("Trailing bytes after JSON value");
                return Value(Json(std::move(root)));
            }
        case TypeID::Array: {
            if (size < 4) throw std::runtime_error("Buffer too small for Array");
            std::uint32_t count = read_le<std::uint32_t>(ptr);
            std::size_t offset = 4;
            TypeID element_type = TypeID::Invalid;
            if (size - offset >= sizeof(std::uint16_t) &&
                read_le<std::uint16_t>(ptr + offset) == 0xffff) {
                if (size - offset < 2 * sizeof(std::uint16_t)) {
                    throw std::runtime_error("Buffer too small for Array element type");
                }
                offset += sizeof(std::uint16_t);
                element_type = static_cast<TypeID>(read_le<std::uint16_t>(ptr + offset));
                offset += sizeof(std::uint16_t);
            }
            Array arr(element_type);
            for (std::uint32_t i = 0; i < count; ++i) {
                if (offset + 2 > size) throw std::runtime_error("Buffer too small for Array elem type");
                std::uint16_t tid = read_le<std::uint16_t>(ptr + offset);
                offset += 2;
                if (offset + 4 > size) throw std::runtime_error("Buffer too small for Array element size");
                std::uint32_t elem_size = read_le<std::uint32_t>(ptr + offset);
                offset += 4;
                if (offset + elem_size > size) throw std::runtime_error("Buffer too small for Array element");
                
                std::vector<std::uint8_t> elem_bytes(ptr + offset, ptr + offset + elem_size);
                arr.push_back(TypeSerializer::deserialize(elem_bytes, static_cast<TypeID>(tid)));
                offset += elem_size;
            }
            return Value(std::move(arr));
        }
        case TypeID::DICT: {
            if (size < 4) throw std::runtime_error("Buffer too small for Dict");
            std::uint32_t count = read_le<std::uint32_t>(ptr);
            std::size_t offset = 4;
            Dict dict;
            for (std::uint32_t i = 0; i < count; ++i) {
                if (offset + 4 > size) throw std::runtime_error("Buffer too small for Dict key size");
                std::uint32_t k_size = read_le<std::uint32_t>(ptr + offset);
                offset += 4;
                if (offset + k_size > size) throw std::runtime_error("Buffer too small for Dict key");
                std::string k(reinterpret_cast<const char*>(ptr + offset), k_size);
                offset += k_size;
                
                if (offset + 2 > size) throw std::runtime_error("Buffer too small for Dict elem type");
                std::uint16_t tid = read_le<std::uint16_t>(ptr + offset);
                offset += 2;
                if (offset + 4 > size) throw std::runtime_error("Buffer too small for Dict element size");
                std::uint32_t elem_size = read_le<std::uint32_t>(ptr + offset);
                offset += 4;
                if (offset + elem_size > size) throw std::runtime_error("Buffer too small for Dict element");
                
                std::vector<std::uint8_t> elem_bytes(ptr + offset, ptr + offset + elem_size);
                dict.set(k, TypeSerializer::deserialize(elem_bytes, static_cast<TypeID>(tid)));
                offset += elem_size;
            }
            return Value(std::move(dict));
        }
        case TypeID::JSONB:
            return Value(std::string(reinterpret_cast<const char*>(ptr), size), TypeID::JSONB);
        case TypeID::Enum:
            if (size < 8) throw std::runtime_error("Buffer too small for enum");
            if (read_le<std::uint32_t>(ptr + 4) != size - 8) {
                throw std::runtime_error("Invalid enum label size");
            }
            return Value(read_le<std::uint32_t>(ptr),
                         std::string(reinterpret_cast<const char*>(ptr + 8), size - 8));
        case TypeID::Bit:
            return Value(std::string(reinterpret_cast<const char*>(ptr), size), TypeID::Bit);
        case TypeID::VarBit:
            return Value(std::string(reinterpret_cast<const char*>(ptr), size), TypeID::VarBit);
        case TypeID::Inet:
            return Value(std::string(reinterpret_cast<const char*>(ptr), size), TypeID::Inet);
        case TypeID::Cidr:
            return Value(std::string(reinterpret_cast<const char*>(ptr), size), TypeID::Cidr);
        case TypeID::MacAddr:
            return Value(std::string(reinterpret_cast<const char*>(ptr), size), TypeID::MacAddr);
        case TypeID::Range:
            return Value(std::string(reinterpret_cast<const char*>(ptr), size), TypeID::Range);
        default:
            throw std::runtime_error("Deserialization not fully implemented for this type in V1");
    }
}

} // namespace nemo::types
