#include "netease_json.hpp"
#include <winrt/Windows.Foundation.Collections.h>
#include <algorithm>
#include <stdexcept>

using namespace winrt::Windows::Data::Json;

namespace music::netease {

Json parseJson(std::string_view body) {
    try {
        auto text = winrt::to_hstring(std::string(body));
        return JsonObject::Parse(text);
    } catch (...) {
        throw std::runtime_error("服务返回数据格式异常");
    }
}

JsonValue field(const Json& obj, const wchar_t* key) {
    if (!obj) return nullptr;
    try { return obj.GetNamedValue(key); } catch (...) { return nullptr; }
}

Json child(const Json& obj, const wchar_t* key) {
    auto v = field(obj, key);
    if (!v || v.ValueType() != JsonValueType::Object) return nullptr;
    return v.GetObject();
}

JsonArray array(const Json& obj, const wchar_t* key) {
    auto v = field(obj, key);
    if (!v || v.ValueType() != JsonValueType::Array) return nullptr;
    return v.GetArray();
}

std::string jsonToString(const JsonValue& value) {
    if (!value) return {};
    if (value.ValueType() != JsonValueType::String) return {};
    try { return winrt::to_string(value.GetString()); } catch (...) { return {}; }
}

std::string jsonToString(const Json& value) {
    if (!value) return {};
    return winrt::to_string(value.Stringify());
}

std::string getString(const Json& obj, std::initializer_list<const wchar_t*> keys) {
    for (auto k : keys) {
        auto s = jsonToString(field(obj, k));
        if (!s.empty()) return s;
    }
    return {};
}

std::int64_t getInt(const Json& obj, std::initializer_list<const wchar_t*> keys, std::int64_t fallback) {
    for (auto k : keys) {
        auto v = field(obj, k);
        if (!v) continue;
        try {
            if (v.ValueType() == JsonValueType::Number) return static_cast<std::int64_t>(v.GetNumber());
            if (v.ValueType() == JsonValueType::String) {
                auto s = winrt::to_string(v.GetString());
                size_t pos = 0;
                std::int64_t out = std::stoll(s, &pos);
                if (pos == s.size()) return out;
            }
        } catch (...) {}
    }
    return fallback;
}

double getDouble(const Json& obj, std::initializer_list<const wchar_t*> keys, double fallback) {
    for (auto k : keys) {
        auto v = field(obj, k);
        if (!v) continue;
        try {
            if (v.ValueType() == JsonValueType::Number) return v.GetNumber();
            if (v.ValueType() == JsonValueType::String) {
                auto s = winrt::to_string(v.GetString());
                size_t pos = 0;
                double out = std::stod(s, &pos);
                if (pos == s.size()) return out;
            }
        } catch (...) {}
    }
    return fallback;
}

bool getBool(const Json& obj, const wchar_t* key, bool fallback) {
    auto v = field(obj, key);
    if (!v) return fallback;
    try {
        if (v.ValueType() == JsonValueType::Boolean) return v.GetBoolean();
        if (v.ValueType() == JsonValueType::Number) return v.GetNumber() != 0;
    } catch (...) {}
    return fallback;
}

std::string trim(std::string_view s) {
    auto start = s.find_first_not_of(" \t\r\n");
    if (start == std::string_view::npos) return {};
    auto end = s.find_last_not_of(" \t\r\n");
    return std::string(s.substr(start, end - start + 1));
}

std::string joinArtists(const JsonArray& artists) {
    std::string out;
    if (!artists) return out;
    for (uint32_t i = 0; i < artists.Size(); ++i) {
        auto row = artists.GetAt(i);
        if (row.ValueType() != JsonValueType::Object) continue;
        auto name = getString(row.GetObject(), {L"name"});
        if (name.empty()) continue;
        if (!out.empty()) out += " / ";
        out += name;
    }
    return out;
}

} // namespace music::netease
