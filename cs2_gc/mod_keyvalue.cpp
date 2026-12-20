#include "stdafx.h"
#include "mod_internal.h"

namespace ModLoader
{

// ------------------------------------------------------------------ KeyValues text scanning

namespace
{

struct Token
{
    enum Type
    {
        String,
        Open,
        Close,
        End,
    };

    Type type;
    size_t start; // first character of the token
    size_t end; // one past the token
};

class Scanner
{
public:
    explicit Scanner(std::string_view text, size_t pos = 0)
        : m_text{ text }
        , m_pos{ pos }
    {
        // utf-8 bom (the localization files have one)
        if (m_pos == 0 && m_text.starts_with("\xEF\xBB\xBF"))
        {
            m_pos = 3;
        }
    }

    Token Next()
    {
        while (true)
        {
            SkipWhitespace();
            if (m_pos >= m_text.size())
            {
                return { Token::End, m_pos, m_pos };
            }

            char c = m_text[m_pos];
            if (c == '/' && m_pos + 1 < m_text.size() && m_text[m_pos + 1] == '/')
            {
                // comment until the end of the line
                while (m_pos < m_text.size() && m_text[m_pos] != '\n')
                {
                    m_pos++;
                }
                continue;
            }

            if (c == '[')
            {
                // [$WIN32] style conditional, not a key or value
                while (m_pos < m_text.size() && m_text[m_pos] != ']' && m_text[m_pos] != '\n')
                {
                    m_pos++;
                }
                m_pos++;
                continue;
            }

            size_t start = m_pos;
            if (c == '{')
            {
                m_pos++;
                return { Token::Open, start, m_pos };
            }

            if (c == '}')
            {
                m_pos++;
                return { Token::Close, start, m_pos };
            }

            if (c == '"')
            {
                m_pos++;
                while (m_pos < m_text.size() && m_text[m_pos] != '"')
                {
                    // escaped character (\" \\ \n)
                    m_pos += (m_text[m_pos] == '\\') ? 2 : 1;
                }
                m_pos++;
                return { Token::String, start, (std::min)(m_pos, m_text.size()) };
            }

            // unquoted token
            while (m_pos < m_text.size() && !IsSpace(m_text[m_pos]) && m_text[m_pos] != '{' && m_text[m_pos] != '}' && m_text[m_pos] != '"')
            {
                m_pos++;
            }
            return { Token::String, start, m_pos };
        }
    }

    // string token contents without the quotes
    std::string_view Value(const Token &token) const
    {
        std::string_view value = m_text.substr(token.start, token.end - token.start);
        if (value.size() >= 2 && value.front() == '"' && value.back() == '"')
        {
            value = value.substr(1, value.size() - 2);
        }
        return value;
    }

    // skips a block whose opening brace was just read, returns the closing brace (End if unterminated)
    Token SkipBlock()
    {
        int depth = 1;
        Token token;
        while (depth > 0)
        {
            token = Next();
            if (token.type == Token::End)
            {
                return token;
            }

            depth += (token.type == Token::Open) ? 1 : (token.type == Token::Close) ? -1 : 0;
        }
        return token;
    }

private:
    static bool IsSpace(char c)
    {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n';
    }

    void SkipWhitespace()
    {
        while (m_pos < m_text.size() && IsSpace(m_text[m_pos]))
        {
            m_pos++;
        }
    }

    std::string_view m_text;
    size_t m_pos{};
};

struct Section
{
    std::string name; // lowercase
    size_t bodyStart; // right after the opening brace
    size_t bodyEnd; // at the closing brace
};

struct Child
{
    std::string key; // lowercase
    size_t start; // key token
    size_t valueStart; // value token (string) or opening brace (block)
    size_t end; // one past the value / closing brace
    bool block;
};

// "root" { "a" "b"  "section" { ... } ... } -> the root's sections, false on malformed text
bool ParseRoot(std::string_view text, std::vector<Section> &sections, size_t &rootClose, std::string &error)
{
    Scanner scanner{ text };

    Token rootName = scanner.Next();
    Token rootOpen = scanner.Next();
    if (rootName.type != Token::String || rootOpen.type != Token::Open)
    {
        error = "expected \"root\" {";
        return false;
    }

    while (true)
    {
        Token key = scanner.Next();
        if (key.type == Token::Close)
        {
            rootClose = key.start;
            return true;
        }

        if (key.type != Token::String)
        {
            error = std::format("expected a key at offset {}", key.start);
            return false;
        }

        Token value = scanner.Next();
        if (value.type == Token::String)
        {
            continue;
        }

        if (value.type != Token::Open)
        {
            error = std::format("expected a value after '{}'", scanner.Value(key));
            return false;
        }

        Token close = scanner.SkipBlock();
        if (close.type == Token::End)
        {
            error = std::format("unterminated block '{}'", scanner.Value(key));
            return false;
        }

        sections.push_back({ Lower(scanner.Value(key)), value.end, close.start });
    }
}

// the direct children of a section body
bool ParseChildren(std::string_view text, const Section &section, std::vector<Child> &children)
{
    Scanner scanner{ text, section.bodyStart };

    while (true)
    {
        Token key = scanner.Next();
        if (key.type == Token::Close || key.start >= section.bodyEnd)
        {
            return true;
        }

        if (key.type != Token::String)
        {
            return false;
        }

        Token value = scanner.Next();
        if (value.type == Token::String)
        {
            children.push_back({ Lower(scanner.Value(key)), key.start, value.start, value.end, false });
            continue;
        }

        if (value.type != Token::Open)
        {
            return false;
        }

        Token close = scanner.SkipBlock();
        if (close.type == Token::End)
        {
            return false;
        }

        children.push_back({ Lower(scanner.Value(key)), key.start, value.start, close.end, true });
    }
}

} // namespace

// DeepOverride: the custom block's children into the base blocks of the same path (a block can be
// there more than once, items_game.txt has 144 "client_loot_lists"). Edits are collected as
// replacements and as inserts at a block's end (one text per position, in order)
static bool DeepMergeBlock(std::string_view baseText, const std::vector<Section> &baseBlocks, std::string_view customText,
    const Section &customBlock, const std::string &path, std::vector<std::tuple<size_t, size_t, std::string>> &replace,
    std::map<size_t, std::string> &insert, MergeReport &report, std::string &error)
{
    std::vector<Child> customChildren;
    if (!ParseChildren(customText, customBlock, customChildren))
    {
        error = std::format("mod: can't parse '{}'", path);
        return false;
    }

    std::vector<std::vector<Child>> baseChildren(baseBlocks.size());
    for (size_t i = 0; i < baseBlocks.size(); i++)
    {
        if (!ParseChildren(baseText, baseBlocks[i], baseChildren[i]))
        {
            error = std::format("base: can't parse '{}'", path);
            return false;
        }
    }

    for (const Child &custom : customChildren)
    {
        std::string id = path + "/" + custom.key;
        std::vector<Section> sameBlocks; // the base's blocks of this key, to merge into
        const Child *sameText = nullptr;
        bool mismatch = false;
        for (const std::vector<Child> &children : baseChildren)
        {
            for (const Child &base : children)
            {
                if (base.key != custom.key)
                {
                    continue;
                }

                if (base.block != custom.block)
                {
                    mismatch = true;
                }
                else if (base.block)
                {
                    sameBlocks.push_back({ base.key, base.valueStart + 1, base.end - 1 });
                }
                else if (!sameText)
                {
                    sameText = &base;
                }
            }
        }

        if (custom.block && !sameBlocks.empty())
        {
            Section customBody{ custom.key, custom.valueStart + 1, custom.end - 1 };
            if (!DeepMergeBlock(baseText, sameBlocks, customText, customBody, id, replace, insert, report, error))
            {
                return false;
            }
        }
        else if (!custom.block && sameText)
        {
            replace.emplace_back(sameText->valueStart, sameText->end - sameText->valueStart,
                std::string{ customText.substr(custom.valueStart, custom.end - custom.valueStart) });
            report.overridden.push_back(id);
        }
        else if (mismatch)
        {
            report.skipped.push_back(id);
        }
        else
        {
            insert[baseBlocks.front().bodyEnd] += std::format("\n\t\t{}", customText.substr(custom.start, custom.end - custom.start));
            report.added++;
            report.addedKeys.push_back(id);
        }
    }

    return true;
}

static bool DeepMerge(std::string &baseText, std::string_view customText, MergeReport &report, std::string &error)
{
    std::vector<Section> baseSections, customSections;
    size_t baseClose = 0, customClose = 0;
    if (!ParseRoot(baseText, baseSections, baseClose, error))
    {
        error = "base: " + error;
        return false;
    }
    if (!ParseRoot(customText, customSections, customClose, error))
    {
        error = "mod: " + error;
        return false;
    }

    std::vector<std::tuple<size_t, size_t, std::string>> replace;
    std::map<size_t, std::string> insert;
    for (const Section &custom : customSections)
    {
        std::vector<Section> same;
        std::copy_if(baseSections.begin(), baseSections.end(), std::back_inserter(same), [&](const Section &s) { return s.name == custom.name; });
        if (same.empty())
        {
            insert[baseClose] += std::format("\t\"{}\"\n\t{{{}}}\n", custom.name, customText.substr(custom.bodyStart, custom.bodyEnd - custom.bodyStart));
            report.added++;
            report.addedKeys.push_back(custom.name);
            continue;
        }

        if (!DeepMergeBlock(baseText, same, customText, custom, custom.name, replace, insert, report, error))
        {
            return false;
        }
    }

    // back to front; at one position the insert goes after a replacement that ends there
    std::vector<std::tuple<size_t, size_t, std::string>> edits = std::move(replace);
    for (auto &[position, text] : insert)
    {
        edits.emplace_back(position, 0, text + "\n\t");
    }
    std::stable_sort(edits.begin(), edits.end(), [](const auto &a, const auto &b) { return std::get<0>(a) > std::get<0>(b); });
    for (const auto &[position, length, text] : edits)
    {
        baseText.replace(position, length, text);
    }

    std::vector<Section> check;
    size_t checkClose = 0;
    if (!ParseRoot(baseText, check, checkClose, error))
    {
        error = "merged: " + error;
        return false;
    }
    return true;
}

bool MergeDeepSections(std::string &baseText, std::string_view customText, MergeReport &report, std::string &error)
{
    return DeepMerge(baseText, customText, report, error);
}

bool MergeSections(std::string &baseText, std::string_view customText, MergeMode mode, MergeReport &report, std::string &error)
{
    if (mode == MergeMode::DeepOverride)
    {
        return DeepMerge(baseText, customText, report, error);
    }

    std::vector<Section> baseSections, customSections;
    size_t baseClose = 0, customClose = 0;

    if (!ParseRoot(baseText, baseSections, baseClose, error))
    {
        error = "base: " + error;
        return false;
    }

    if (!ParseRoot(customText, customSections, customClose, error))
    {
        error = "mod: " + error;
        return false;
    }

    // (position, length to replace, text), applied back to front so earlier offsets stay valid
    struct Edit
    {
        size_t position;
        size_t length;
        std::string text;
    };
    std::vector<Edit> edits;

    // a section can show up in custom more than once, collect per name
    std::map<std::string, std::string> appendTo; // section name -> children text to add
    std::map<std::string, std::map<std::string, Child>> baseChildren; // section name -> key -> child

    for (const Section &custom : customSections)
    {
        // what the base already has for this section, all occurrences (items_game.txt has
        // e.g. 144 client_loot_lists blocks)
        auto [known, inserted] = baseChildren.try_emplace(custom.name);
        if (inserted)
        {
            for (const Section &base : baseSections)
            {
                if (base.name != custom.name)
                {
                    continue;
                }

                std::vector<Child> children;
                if (!ParseChildren(baseText, base, children))
                {
                    error = std::format("base: can't parse section '{}'", custom.name);
                    return false;
                }

                for (Child &child : children)
                {
                    known->second.try_emplace(child.key, child);
                }
            }
        }

        std::vector<Child> children;
        if (!ParseChildren(customText, custom, children))
        {
            error = std::format("mod: can't parse section '{}'", custom.name);
            return false;
        }

        for (const Child &child : children)
        {
            std::string id = custom.name + "/" + child.key;
            auto existing = known->second.find(child.key);
            if (existing != known->second.end())
            {
                bool replaceable = mode == MergeMode::OverrideExisting && !child.block && !existing->second.block
                    && existing->second.start < baseText.size() && existing->second.end <= baseText.size();
                if (replaceable && existing->second.valueStart != std::string::npos)
                {
                    edits.push_back({ existing->second.valueStart, existing->second.end - existing->second.valueStart,
                        std::string{ customText.substr(child.valueStart, child.end - child.valueStart) } });
                    report.overridden.push_back(id);

                    // a second override of the same key in this merge would overlap, keep the first
                    existing->second.valueStart = std::string::npos;
                }
                else
                {
                    report.skipped.push_back(id);
                }
                continue;
            }

            appendTo[custom.name] += std::format("\n\t\t{}", customText.substr(child.start, child.end - child.start));
            known->second.try_emplace(child.key, Child{ child.key, std::string::npos, std::string::npos, std::string::npos, child.block });
            report.added++;
            report.addedKeys.push_back(id);
        }
    }

    for (const auto &[name, text] : appendTo)
    {
        auto it = std::find_if(baseSections.begin(), baseSections.end(), [&](const Section &s) { return s.name == name; });
        if (it != baseSections.end())
        {
            // at the end of the section: the client parses paint_kits (and others) in order and the
            // first entry ("0", the default) is the template for the rest, a custom kit in front of
            // it crashes the client's schema init
            edits.push_back({ it->bodyEnd, 0, std::format("\n\t\t// cs2_gc mods{}\n\t", text) });
        }
        else
        {
            edits.push_back({ baseClose, 0, std::format("\t\"{}\"\n\t{{{}\n\t}}\n", name, text) });
        }
    }

    std::stable_sort(edits.begin(), edits.end(), [](const Edit &a, const Edit &b) { return a.position > b.position; });
    for (const Edit &edit : edits)
    {
        baseText.replace(edit.position, edit.length, edit.text);
    }

    // still balanced? a broken items_game.txt is a fatal error in the client
    std::vector<Section> check;
    size_t checkClose = 0;
    if (!ParseRoot(baseText, check, checkClose, error))
    {
        error = "merged: " + error;
        return false;
    }

    return true;
}

} // namespace ModLoader
