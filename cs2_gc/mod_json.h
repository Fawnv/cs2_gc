#pragma once

// Minimal strict JSON reader/writer for CSForge's mod.json (no external dependency)

namespace ModLoader
{

struct JsonValue
{
    enum class Type
    {
        Null,
        Bool,
        Number,
        String,
        Array,
        Object,
    };

    Type type{ Type::Null };
    bool boolean{};
    std::string text; // String: the value; Number: it as written
    std::vector<JsonValue> items; // Array
    std::vector<std::pair<std::string, JsonValue>> members; // Object, in file order

    const JsonValue *Find(std::string_view key) const;
    JsonValue *Find(std::string_view key);
};

// strict JSON: no comments, no trailing commas, no duplicate keys; an error names the line
bool ParseJson(std::string_view text, JsonValue &out, std::string &error);

// pretty printed, two spaces per level, members in their order, ends with a newline
std::string WriteJson(const JsonValue &value);

} // namespace ModLoader
