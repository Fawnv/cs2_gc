#include "stdafx.h"
#include "mod_json.h"

namespace ModLoader
{

const JsonValue *JsonValue::Find(std::string_view key) const
{
    for (const auto &[name, value] : members)
    {
        if (name == key)
        {
            return &value;
        }
    }
    return nullptr;
}

JsonValue *JsonValue::Find(std::string_view key)
{
    return const_cast<JsonValue *>(static_cast<const JsonValue *>(this)->Find(key));
}

namespace
{

void AppendUtf8(std::string &out, uint32_t code)
{
    if (code <= 0x7F)
    {
        out.push_back(static_cast<char>(code));
    }
    else if (code <= 0x7FF)
    {
        out.push_back(static_cast<char>(0xC0 | (code >> 6)));
        out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    }
    else if (code <= 0xFFFF)
    {
        out.push_back(static_cast<char>(0xE0 | (code >> 12)));
        out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    }
    else
    {
        out.push_back(static_cast<char>(0xF0 | (code >> 18)));
        out.push_back(static_cast<char>(0x80 | ((code >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    }
}

class JsonParser
{
public:
    explicit JsonParser(std::string_view text) : m_text(text) {}

    bool Parse(JsonValue &out, std::string &error)
    {
        if (m_text.starts_with("\xEF\xBB\xBF"))
        {
            m_pos = 3;
        }

        SkipWhitespace();
        if (!ParseValue(out, 0, error))
        {
            return false;
        }

        SkipWhitespace();
        if (m_pos != m_text.size())
        {
            return Fail(error, "unexpected text after the top value");
        }
        return true;
    }

private:
    std::string_view m_text;
    size_t m_pos{};
    int m_line{ 1 };

    bool Fail(std::string &error, std::string_view message)
    {
        error = std::format("line {}: {}", m_line, message);
        return false;
    }

    void SkipWhitespace()
    {
        while (m_pos < m_text.size())
        {
            char c = m_text[m_pos];
            if (c == '\n')
            {
                m_line++;
            }
            else if (c != ' ' && c != '\t' && c != '\r')
            {
                break;
            }
            m_pos++;
        }
    }

    bool ParseValue(JsonValue &out, int depth, std::string &error)
    {
        if (depth > 64)
        {
            return Fail(error, "nested too deep");
        }
        if (m_pos >= m_text.size())
        {
            return Fail(error, "unexpected end of the file");
        }

        char c = m_text[m_pos];
        switch (c)
        {
        case '{':
            return ParseObject(out, depth, error);
        case '[':
            return ParseArray(out, depth, error);
        case '"':
            out = JsonValue{};
            out.type = JsonValue::Type::String;
            return ParseString(out.text, error);
        case 't':
            if (!ExpectLiteral("true"))
            {
                return Fail(error, "expected 'true'");
            }
            out = JsonValue{};
            out.type = JsonValue::Type::Bool;
            out.boolean = true;
            return true;
        case 'f':
            if (!ExpectLiteral("false"))
            {
                return Fail(error, "expected 'false'");
            }
            out = JsonValue{};
            out.type = JsonValue::Type::Bool;
            return true;
        case 'n':
            if (!ExpectLiteral("null"))
            {
                return Fail(error, "expected 'null'");
            }
            out = JsonValue{};
            return true;
        default:
            if (c == '-' || (c >= '0' && c <= '9'))
            {
                return ParseNumber(out, error);
            }
            return Fail(error, std::format("unexpected character '{}'", c));
        }
    }

    bool ExpectLiteral(std::string_view literal)
    {
        if (m_text.substr(m_pos, literal.size()) != literal)
        {
            return false;
        }
        m_pos += literal.size();
        return true;
    }

    bool ParseHex4(uint32_t &out, std::string &error)
    {
        if (m_pos + 4 > m_text.size())
        {
            return Fail(error, "bad \\u escape");
        }

        uint32_t value = 0;
        for (int i = 0; i < 4; i++)
        {
            char c = m_text[m_pos++];
            uint32_t digit;
            if (c >= '0' && c <= '9')
            {
                digit = static_cast<uint32_t>(c - '0');
            }
            else if (c >= 'a' && c <= 'f')
            {
                digit = static_cast<uint32_t>(c - 'a' + 10);
            }
            else if (c >= 'A' && c <= 'F')
            {
                digit = static_cast<uint32_t>(c - 'A' + 10);
            }
            else
            {
                return Fail(error, "bad \\u escape");
            }
            value = value * 16 + digit;
        }
        out = value;
        return true;
    }

    bool ParseString(std::string &out, std::string &error)
    {
        // at the opening quote
        m_pos++;
        out.clear();
        while (true)
        {
            if (m_pos >= m_text.size())
            {
                return Fail(error, "unterminated string");
            }

            unsigned char c = static_cast<unsigned char>(m_text[m_pos++]);
            if (c == '"')
            {
                return true;
            }
            if (c < 0x20)
            {
                return Fail(error, "control character in a string");
            }
            if (c != '\\')
            {
                out.push_back(static_cast<char>(c));
                continue;
            }

            if (m_pos >= m_text.size())
            {
                return Fail(error, "unterminated string");
            }
            char escaped = m_text[m_pos++];
            switch (escaped)
            {
            case '"':
                out.push_back('"');
                break;
            case '\\':
                out.push_back('\\');
                break;
            case '/':
                out.push_back('/');
                break;
            case 'b':
                out.push_back('\b');
                break;
            case 'f':
                out.push_back('\f');
                break;
            case 'n':
                out.push_back('\n');
                break;
            case 'r':
                out.push_back('\r');
                break;
            case 't':
                out.push_back('\t');
                break;
            case 'u':
            {
                uint32_t code = 0;
                if (!ParseHex4(code, error))
                {
                    return false;
                }
                if (code >= 0xD800 && code <= 0xDBFF)
                {
                    if (m_pos + 1 >= m_text.size() || m_text[m_pos] != '\\' || m_text[m_pos + 1] != 'u')
                    {
                        return Fail(error, "a high surrogate without its low surrogate");
                    }
                    m_pos += 2;
                    uint32_t low = 0;
                    if (!ParseHex4(low, error))
                    {
                        return false;
                    }
                    if (low < 0xDC00 || low > 0xDFFF)
                    {
                        return Fail(error, "a high surrogate without its low surrogate");
                    }
                    code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
                }
                else if (code >= 0xDC00 && code <= 0xDFFF)
                {
                    return Fail(error, "a low surrogate on its own");
                }
                AppendUtf8(out, code);
                break;
            }
            default:
                return Fail(error, "unknown escape in a string");
            }
        }
    }

    bool ParseNumber(JsonValue &out, std::string &error)
    {
        size_t start = m_pos;
        auto digits = [&]() {
            size_t from = m_pos;
            while (m_pos < m_text.size() && m_text[m_pos] >= '0' && m_text[m_pos] <= '9')
            {
                m_pos++;
            }
            return m_pos - from;
        };

        if (m_text[m_pos] == '-')
        {
            m_pos++;
        }
        if (m_pos < m_text.size() && m_text[m_pos] == '0')
        {
            m_pos++;
        }
        else if (digits() == 0)
        {
            return Fail(error, "bad number");
        }
        if (m_pos < m_text.size() && m_text[m_pos] == '.')
        {
            m_pos++;
            if (digits() == 0)
            {
                return Fail(error, "bad number");
            }
        }
        if (m_pos < m_text.size() && (m_text[m_pos] == 'e' || m_text[m_pos] == 'E'))
        {
            m_pos++;
            if (m_pos < m_text.size() && (m_text[m_pos] == '+' || m_text[m_pos] == '-'))
            {
                m_pos++;
            }
            if (digits() == 0)
            {
                return Fail(error, "bad number");
            }
        }

        out = JsonValue{};
        out.type = JsonValue::Type::Number;
        out.text = std::string{ m_text.substr(start, m_pos - start) };
        return true;
    }

    bool ParseArray(JsonValue &out, int depth, std::string &error)
    {
        m_pos++; // [
        out = JsonValue{};
        out.type = JsonValue::Type::Array;

        SkipWhitespace();
        if (m_pos < m_text.size() && m_text[m_pos] == ']')
        {
            m_pos++;
            return true;
        }

        while (true)
        {
            SkipWhitespace();
            JsonValue item;
            if (!ParseValue(item, depth + 1, error))
            {
                return false;
            }
            out.items.push_back(std::move(item));

            SkipWhitespace();
            if (m_pos >= m_text.size())
            {
                return Fail(error, "unterminated array");
            }
            if (m_text[m_pos] == ',')
            {
                m_pos++;
                continue;
            }
            if (m_text[m_pos] == ']')
            {
                m_pos++;
                return true;
            }
            return Fail(error, "expected ',' or ']' in an array");
        }
    }

    bool ParseObject(JsonValue &out, int depth, std::string &error)
    {
        m_pos++; // {
        out = JsonValue{};
        out.type = JsonValue::Type::Object;

        SkipWhitespace();
        if (m_pos < m_text.size() && m_text[m_pos] == '}')
        {
            m_pos++;
            return true;
        }

        while (true)
        {
            SkipWhitespace();
            if (m_pos >= m_text.size() || m_text[m_pos] != '"')
            {
                return Fail(error, "expected a key");
            }
            std::string key;
            if (!ParseString(key, error))
            {
                return false;
            }

            SkipWhitespace();
            if (m_pos >= m_text.size() || m_text[m_pos] != ':')
            {
                return Fail(error, "expected ':' after a key");
            }
            m_pos++;

            SkipWhitespace();
            JsonValue value;
            if (!ParseValue(value, depth + 1, error))
            {
                return false;
            }

            if (out.Find(key))
            {
                return Fail(error, std::format("duplicate key \"{}\"", key));
            }
            out.members.emplace_back(std::move(key), std::move(value));

            SkipWhitespace();
            if (m_pos >= m_text.size())
            {
                return Fail(error, "unterminated object");
            }
            if (m_text[m_pos] == ',')
            {
                m_pos++;
                continue;
            }
            if (m_text[m_pos] == '}')
            {
                m_pos++;
                return true;
            }
            return Fail(error, "expected ',' or '}' in an object");
        }
    }
};

void WriteIndent(std::string &out, int indent)
{
    out.append(static_cast<size_t>(indent), ' ');
}

void WriteJsonString(std::string &out, std::string_view text)
{
    out.push_back('"');
    for (unsigned char c : text)
    {
        switch (c)
        {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\b':
            out += "\\b";
            break;
        case '\f':
            out += "\\f";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (c < 0x20)
            {
                out += std::format("\\u{:04x}", static_cast<unsigned>(c));
            }
            else
            {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    out.push_back('"');
}

void WriteJsonValue(std::string &out, const JsonValue &value, int indent)
{
    switch (value.type)
    {
    case JsonValue::Type::Null:
        out += "null";
        break;
    case JsonValue::Type::Bool:
        out += value.boolean ? "true" : "false";
        break;
    case JsonValue::Type::Number:
        out += value.text.empty() ? "0" : value.text;
        break;
    case JsonValue::Type::String:
        WriteJsonString(out, value.text);
        break;
    case JsonValue::Type::Array:
        if (value.items.empty())
        {
            out += "[]";
            break;
        }
        out += "[\n";
        for (size_t i = 0; i < value.items.size(); i++)
        {
            WriteIndent(out, indent + 2);
            WriteJsonValue(out, value.items[i], indent + 2);
            out += i + 1 < value.items.size() ? ",\n" : "\n";
        }
        WriteIndent(out, indent);
        out.push_back(']');
        break;
    case JsonValue::Type::Object:
        if (value.members.empty())
        {
            out += "{}";
            break;
        }
        out += "{\n";
        for (size_t i = 0; i < value.members.size(); i++)
        {
            WriteIndent(out, indent + 2);
            WriteJsonString(out, value.members[i].first);
            out += ": ";
            WriteJsonValue(out, value.members[i].second, indent + 2);
            out += i + 1 < value.members.size() ? ",\n" : "\n";
        }
        WriteIndent(out, indent);
        out.push_back('}');
        break;
    }
}

} // namespace

bool ParseJson(std::string_view text, JsonValue &out, std::string &error)
{
    JsonParser parser{ text };
    return parser.Parse(out, error);
}

std::string WriteJson(const JsonValue &value)
{
    std::string out;
    WriteJsonValue(out, value, 0);
    out.push_back('\n');
    return out;
}

} // namespace ModLoader
