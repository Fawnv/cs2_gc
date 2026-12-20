#pragma once

// Versions and version ranges for CSForge's mod.json ("version", "depends", "game_build").
// A version is one to four dot separated numbers (MAJOR.MINOR.PATCH.BUILD, missing ones are 0)
// with an optional semver style pre-release (-beta.2); +build is ignored.
// A range is comparators (= > >= < <= ^ ~) separated by spaces or commas (all must hold),
// alternatives separated by ||; "*" or an empty text means any version.
// A bare partial version is a prefix range (1.2 = >=1.2.0 <1.3.0), a full one is exact.

namespace ModLoader
{

struct Version
{
    uint32_t parts[4]{};
    size_t count{}; // how many numbers the text had (1..4)
    std::string prerelease; // the text after '-', empty if none
};

bool ParseVersion(std::string_view text, Version &out, std::string &error);
// like strcmp: <0, 0, >0
int CompareVersions(const Version &a, const Version &b);

struct VersionRange
{
    enum class Op
    {
        Equal,
        Greater,
        GreaterOrEqual,
        Less,
        LessOrEqual,
    };

    struct Comparator
    {
        Op op{ Op::Equal };
        Version version;
    };

    // alternatives OR'd together, each a list of comparators AND'd together; empty = any version
    std::vector<std::vector<Comparator>> alternatives;

    bool Any() const;
};

bool ParseVersionRange(std::string_view text, VersionRange &out, std::string &error);
bool MatchesVersion(const VersionRange &range, const Version &version);

} // namespace ModLoader
