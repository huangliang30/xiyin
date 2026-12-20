#pragma once
// Small JSON helpers over WinRT Windows.Data.Json (already linked via windowsapp.lib).
// Pure functions; no network/IO. Parsing functions in NeteaseMusicProvider are fixture-testable.
#include <winrt/Windows.Data.Json.h>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace music::netease {

using Json = winrt::Windows::Data::Json::JsonObject;
using JsonValue = winrt::Windows::Data::Json::IJsonValue;
using JsonArray = winrt::Windows::Data::Json::JsonArray;
using winrt::Windows::Data::Json::JsonObject;
using winrt::Windows::Data::Json::JsonValueType;

// Throws std::runtime_error on malformed JSON.
Json parseJson(std::string_view body);
JsonValue field(const Json& obj, const wchar_t* key);
Json child(const Json& obj, const wchar_t* key);
JsonArray array(const Json& obj, const wchar_t* key);
std::string getString(const Json& obj, std::initializer_list<const wchar_t*> keys);
std::int64_t getInt(const Json& obj, std::initializer_list<const wchar_t*> keys, std::int64_t fallback = 0);
double getDouble(const Json& obj, std::initializer_list<const wchar_t*> keys, double fallback = 0);
bool getBool(const Json& obj, const wchar_t* key, bool fallback = false);
std::string jsonToString(const JsonValue& value);
std::string jsonToString(const Json& value);

// String cleaning / small utilities used by parsers.
std::string trim(std::string_view s);
std::string joinArtists(const JsonArray& artists);

} // namespace music::netease
