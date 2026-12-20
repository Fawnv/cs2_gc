#include "stdafx.h"
#include "mod_version.h"

namespace ModLoader
{

namespace
{

std::string_view TrimView(std::string_view text)
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r' || text.front() == '\n'))
    {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' || text.back() == '\n'))
    {
        text.remove_suffix(1);
    }
    return text;
}

bool IsDigit(char c)
{
    return c >= '0' && c <= '9';
}

bool ValidIdentifiers(std::string_view text)
{
    if (text.empty())
    {
        return false;
    }

    size_t start = 0;
    while (start <= text.size())
    {
        size_t dot = text.find('.', start);
        std::string_view part = dot == std::string_view::npos ? text.substr(start) : text.substr(start, dot - start);
        if (part.empty())
        {
            return false;
        }
        for (char c : part)
        {
            bool ok = IsDigit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-';
            if (!ok)
            {
                return false;
            }
        }
        if (dot == std::string_view::npos)
        {
            break;
        }
        start = dot + 1;
    }
    return true;
}

int ComparePrerelease(std::string_view a, std::string_view b)
{
    size_t ia = 0, ib = 0;
    while (true)
    {
        size_t ea = a.find('.', ia);
        size_t eb = b.find('.', ib);
        if (ea == std::string_view::npos)
        {
            ea = a.size();
        }
        if (eb == std::string_view::npos)
        {
            eb = b.size();
        }

        std::string_view pa = a.substr(ia, ea - ia);
        std::string_view pb = b.substr(ib, eb - ib);
        bool na = std::all_of(pa.begin(), pa.end(), IsDigit);
        bool nb = std::all_of(pb.begin(), pb.end(), IsDigit);

        int cmp;
        if (na && nb)
        {
            while (pa.size() > 1 && pa.front() == '0')
            {
                pa.remove_prefix(1);
            }
            while (pb.size() > 1 && pb.front() == '0')
            {
                pb.remove_prefix(1);
            }
            cmp = pa.size() != pb.size() ? (pa.size() < pb.size() ? -1 : 1) : (pa < pb ? -1 : (pa > pb ? 1 : 0));
        }
        else if (na != nb)
        {
            cmp = na ? -1 : 1;
        }
        else
        {
            cmp = pa < pb ? -1 : (pa > pb ? 1 : 0);
        }
        if (cmp != 0)
        {
            return cmp;
        }

        bool enda = ea == a.size();
        bool endb = eb == b.size();
        if (enda || endb)
        {
            return enda && endb ? 0 : (enda ? -1 : 1);
        }
        ia = ea + 1;
        ib = eb + 1;
    }
}

} // namespace

bool ParseVersion(std::string_view text, Version &out, std::string &error)
{
    text = TrimView(text);
    out = Version{};

    auto bad = [&]() {
        error = std::format("'{}' isn't a version (expected 1 to 4 numbers like 1.2.3, optional -beta.1)", text);
        return false;
    };
    if (text.empty())
    {
        return bad();
    }

    std::string_view core = text;
    size_t plus = core.find('+');
    if (plus != std::string_view::npos)
    {
        if (!ValidIdentifiers(core.substr(plus + 1)))
        {
            return bad();
        }
        core = core.substr(0, plus);
    }

    std::string_view numbers = core;
    std::string_view prerelease;
    size_t dash = core.find('-');
    if (dash != std::string_view::npos)
    {
        numbers = core.substr(0, dash);
        prerelease = core.substr(dash + 1);
        if (!ValidIdentifiers(prerelease))
        {
            return bad();
        }
    }

    size_t start = 0;
    size_t count = 0;
    while (true)
    {
        size_t dot = numbers.find('.', start);
        std::string_view part = dot == std::string_view::npos ? numbers.substr(start) : numbers.substr(start, dot - start);
        if (count >= 4 || part.empty() || part.size() > 10 || !std::all_of(part.begin(), part.end(), IsDigit))
        {
            return bad();
        }

        uint32_t value = 0;
        auto [ptr, ec] = std::from_chars(part.data(), part.data() + part.size(), value);
        if (ec != std::errc{} || ptr != part.data() + part.size())
        {
            return bad();
        }
        out.parts[count++] = value;

        if (dot == std::string_view::npos)
        {
            break;
        }
        start = dot + 1;
    }

    out.count = count;
    out.prerelease = std::string{ prerelease };
    return true;
}

int CompareVersions(const Version &a, const Version &b)
{
    for (size_t i = 0; i < 4; i++)
    {
        if (a.parts[i] != b.parts[i])
        {
            return a.parts[i] < b.parts[i] ? -1 : 1;
        }
    }

    if (a.prerelease.empty() || b.prerelease.empty())
    {
        return a.prerelease.empty() == b.prerelease.empty() ? 0 : (a.prerelease.empty() ? 1 : -1);
    }
    return ComparePrerelease(a.prerelease, b.prerelease);
}

bool VersionRange::Any() const
{
    if (alternatives.empty())
    {
        return true;
    }
    for (const auto &alternative : alternatives)
    {
        if (alternative.empty())
        {
            return true;
        }
    }
    return false;
}

bool ParseVersionRange(std::string_view text, VersionRange &out, std::string &error)
{
    out = VersionRange{};
    text = TrimView(text);
    if (text.empty() || text == "*")
    {
        return true;
    }

    using Op = VersionRange::Op;
    auto addPrefix = [](std::vector<VersionRange::Comparator> &list, const Version &lower, size_t specified) {
        Version upper = lower;
        upper.prerelease.clear();
        upper.parts[specified - 1]++;
        for (size_t i = specified; i < 4; i++)
        {
            upper.parts[i] = 0;
        }
        upper.count = 4;
        list.push_back({ Op::GreaterOrEqual, lower });
        list.push_back({ Op::Less, upper });
    };

    auto isSeparator = [](char c) {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == ',';
    };
    auto isWildcard = [](std::string_view part) {
        return part == "*" || part == "x" || part == "X";
    };
    auto isOperatorChar = [](char c) {
        return c == '=' || c == '>' || c == '<' || c == '^' || c == '~';
    };

    size_t altStart = 0;
    while (true)
    {
        size_t sep = text.find("||", altStart);
        std::string_view alternative = TrimView(text.substr(altStart, sep == std::string_view::npos ? std::string_view::npos : sep - altStart));
        if (alternative.empty())
        {
            error = std::format("an empty part in the version range '{}'", text);
            return false;
        }

        std::vector<VersionRange::Comparator> comparators;
        size_t pos = 0;
        while (true)
        {
            while (pos < alternative.size() && isSeparator(alternative[pos]))
            {
                pos++;
            }
            if (pos >= alternative.size())
            {
                break;
            }

            size_t opStart = pos;
            while (pos < alternative.size() && isOperatorChar(alternative[pos]))
            {
                pos++;
            }
            std::string_view op = alternative.substr(opStart, pos - opStart);
            bool knownOp = op.empty() || op == "=" || op == ">" || op == ">=" || op == "<" || op == "<=" || op == "^" || op == "~";
            if (!knownOp)
            {
                error = std::format("unknown operator '{}' in the version range '{}'", op, text);
                return false;
            }

            while (pos < alternative.size() && isSeparator(alternative[pos]))
            {
                pos++;
            }
            size_t tokenStart = pos;
            while (pos < alternative.size() && !isSeparator(alternative[pos]))
            {
                pos++;
            }
            std::string_view token = alternative.substr(tokenStart, pos - tokenStart);
            if (token.empty())
            {
                error = std::format("missing a version after '{}' in the version range '{}'", op, text);
                return false;
            }

            if (isWildcard(token))
            {
                if (!op.empty())
                {
                    error = std::format("'{}' can't have an operator in the version range '{}'", token, text);
                    return false;
                }
                // any version: this alternative has no comparator, so it matches everything
                continue;
            }

            size_t lastDot = token.rfind('.');
            if (lastDot != std::string_view::npos && isWildcard(token.substr(lastDot + 1)))
            {
                if (!op.empty())
                {
                    error = std::format("'{}' can't have an operator in the version range '{}'", token, text);
                    return false;
                }
                token = token.substr(0, lastDot);
                Version lower;
                std::string versionError;
                if (!ParseVersion(token, lower, versionError))
                {
                    error = std::format("{} in the version range '{}'", versionError, text);
                    return false;
                }
                addPrefix(comparators, lower, lower.count);
                continue;
            }

            Version version;
            std::string versionError;
            if (!ParseVersion(token, version, versionError))
            {
                error = std::format("{} in the version range '{}'", versionError, text);
                return false;
            }

            auto bumpUpper = [&](size_t bump) {
                Version upper = version;
                upper.prerelease.clear();
                upper.parts[bump]++;
                for (size_t i = bump + 1; i < 4; i++)
                {
                    upper.parts[i] = 0;
                }
                upper.count = 4;
                return upper;
            };

            if (op.empty())
            {
                if (version.count <= 2)
                {
                    addPrefix(comparators, version, version.count);
                }
                else
                {
                    comparators.push_back({ Op::Equal, version });
                }
            }
            else if (op == "=")
            {
                comparators.push_back({ Op::Equal, version });
            }
            else if (op == ">")
            {
                comparators.push_back({ Op::Greater, version });
            }
            else if (op == ">=")
            {
                comparators.push_back({ Op::GreaterOrEqual, version });
            }
            else if (op == "<")
            {
                comparators.push_back({ Op::Less, version });
            }
            else if (op == "<=")
            {
                comparators.push_back({ Op::LessOrEqual, version });
            }
            else if (op == "^")
            {
                size_t bump;
                if (version.parts[0] != 0)
                {
                    bump = 0;
                }
                else if (version.count >= 2 && version.parts[1] != 0)
                {
                    bump = 1;
                }
                else if (version.count >= 3 && version.parts[2] != 0)
                {
                    bump = 2;
                }
                else if (version.count >= 4)
                {
                    bump = 3;
                }
                else
                {
                    bump = version.count - 1; // ^0 -> <1, ^0.0 -> <0.1, ^0.0.0 -> <0.0.1
                }
                comparators.push_back({ Op::GreaterOrEqual, version });
                comparators.push_back({ Op::Less, bumpUpper(bump) });
            }
            else // ~
            {
                size_t bump = version.count >= 2 ? 1 : 0;
                comparators.push_back({ Op::GreaterOrEqual, version });
                comparators.push_back({ Op::Less, bumpUpper(bump) });
            }
        }

        out.alternatives.push_back(std::move(comparators));
        if (sep == std::string_view::npos)
        {
            break;
        }
        altStart = sep + 2;
    }

    return true;
}

bool MatchesVersion(const VersionRange &range, const Version &version)
{
    if (range.Any())
    {
        return true;
    }

    for (const auto &alternative : range.alternatives)
    {
        bool all = true;
        for (const auto &comparator : alternative)
        {
            int cmp = CompareVersions(version, comparator.version);
            bool ok = false;
            switch (comparator.op)
            {
            case VersionRange::Op::Equal:
                ok = cmp == 0;
                break;
            case VersionRange::Op::Greater:
                ok = cmp > 0;
                break;
            case VersionRange::Op::GreaterOrEqual:
                ok = cmp >= 0;
                break;
            case VersionRange::Op::Less:
                ok = cmp < 0;
                break;
            case VersionRange::Op::LessOrEqual:
                ok = cmp <= 0;
                break;
            }
            if (!ok)
            {
                all = false;
                break;
            }
        }
        if (all)
        {
            return true;
        }
    }
    return false;
}

} // namespace ModLoader
