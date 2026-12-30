// Isolated offline test for the CSForge native mod ABI v1 host contract.
// It exercises the real NativeMods loader/queue/lifecycle with a test fixture DLL and
// needs neither CS2 nor any private plugin.

#include "stdafx.h"
#include "config.h"
#include "mod_json.h"
#include "native_mod_api.h"
#include "native_mods.h"
#include "platform.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef _WIN32
#include "native_mod_trust_win.h"
#include <mbedtls/sha256.h>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace
{
std::optional<std::string> trustManifestResponse;
unsigned trustManifestRequests{};
}

// Replace the production transport in this test executable. The loader still parses and checks the response.
std::optional<std::string> NativeMods::DownloadTrustManifest()
{
    ++trustManifestRequests;
    return trustManifestResponse;
}
#endif

extern "C" int csforge_native_abi_c_check(void);

namespace
{
namespace fs = std::filesystem;
int g_failures{};

#define CHECK(cond, ...) \
    do \
    { \
        if (!(cond)) \
        { \
            printf("FAIL %s:%d: ", __FILE__, __LINE__); \
            printf(__VA_ARGS__); \
            printf("\n"); \
            ++g_failures; \
        } \
    } while (false)

std::string ReadFile(const fs::path &path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
    {
        return {};
    }
    std::string text;
    char buffer[4096];
    while (in)
    {
        in.read(buffer, sizeof(buffer));
        text.append(buffer, static_cast<size_t>(in.gcount()));
    }
    return text;
}

bool WriteFile(const fs::path &path, std::string_view text)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out)
    {
        return false;
    }
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    return static_cast<bool>(out);
}

std::vector<std::string> Lines(const std::string &text)
{
    std::vector<std::string> lines;
    size_t start = 0;
    while (start <= text.size())
    {
        const size_t end = text.find('\n', start);
        if (end == std::string::npos)
        {
            if (start < text.size())
            {
                lines.push_back(text.substr(start));
            }
            break;
        }
        std::string line = text.substr(start, end - start);
        if (!line.empty() && line.back() == '\r')
        {
            line.pop_back();
        }
        lines.push_back(std::move(line));
        start = end + 1;
    }
    return lines;
}

int CountPrefix(const std::vector<std::string> &lines, std::string_view prefix)
{
    int count = 0;
    for (const std::string &line : lines)
    {
        if (line.starts_with(prefix))
        {
            ++count;
        }
    }
    return count;
}

std::string FirstWithPrefix(const std::vector<std::string> &lines, std::string_view prefix)
{
    for (const std::string &line : lines)
    {
        if (line.starts_with(prefix))
        {
            return line;
        }
    }
    return {};
}

std::string AfterPrefix(const std::string &line, std::string_view prefix)
{
    return line.starts_with(prefix) ? line.substr(prefix.size()) : std::string{};
}

bool SamePath(const fs::path &a, const fs::path &b)
{
    std::error_code ec;
    const fs::path ca = fs::weakly_canonical(a, ec);
    if (ec)
    {
        return a == b;
    }
    std::error_code ec2;
    const fs::path cb = fs::weakly_canonical(b, ec2);
    if (ec2)
    {
        return a == b;
    }
    return ca == cb;
}

#ifdef _WIN32
fs::path PrepareDataDir(const fs::path &requested, fs::path &fixtureDll, const fs::path &fixtureSource,
    const fs::path &legacySource, bool copySecondFixture)
{
    std::error_code ec;
    if (requested.empty())
    {
        printf("FAIL: a new data directory is required\n");
        ++g_failures;
        return {};
    }
    const fs::path dataDir = fs::absolute(requested, ec);
    if (ec)
    {
        printf("FAIL: cannot resolve data directory: %s\n", ec.message().c_str());
        ++g_failures;
        return {};
    }

    // Only use a directory created by this invocation. Never delete or reuse
    // a caller-supplied existing directory. Leave test artifacts for inspection.
    if (!fs::create_directory(dataDir, ec))
    {
        printf("FAIL: data directory must be new with an existing parent: %s (%s)\n",
            dataDir.string().c_str(), ec ? ec.message().c_str() : "already exists");
        ++g_failures;
        return {};
    }

    if (!fs::create_directory(dataDir / "native_mods", ec)
        || !fs::create_directory(dataDir / "fake_game", ec)
        || !fs::create_directory(dataDir / "fake_bin", ec))
    {
        printf("FAIL: cannot prepare %s: %s\n", dataDir.string().c_str(), ec.message().c_str());
        ++g_failures;
        return {};
    }

    if (!fixtureSource.empty())
    {
        fixtureDll = dataDir / "native_mods" / "abi_fixture.dll";
        fs::copy_file(fixtureSource, fixtureDll, fs::copy_options::overwrite_existing, ec);
        if (ec)
        {
            printf("FAIL: cannot copy fixture %s: %s\n", fixtureSource.string().c_str(), ec.message().c_str());
            ++g_failures;
        }
    }
    if (copySecondFixture)
    {
        fs::copy_file(fixtureSource, dataDir / "native_mods" / "abi_fixture_b.dll",
            fs::copy_options::overwrite_existing, ec);
        if (ec)
        {
            printf("FAIL: cannot copy second fixture %s: %s\n", fixtureSource.string().c_str(), ec.message().c_str());
            ++g_failures;
        }
    }
    if (!legacySource.empty())
    {
        fs::copy_file(legacySource, dataDir / "native_mods" / "legacy_fixture.dll",
            fs::copy_options::overwrite_existing, ec);
        if (ec)
        {
            printf("FAIL: cannot copy legacy fixture %s: %s\n", legacySource.string().c_str(), ec.message().c_str());
            ++g_failures;
        }
    }
    return dataDir;
}

int RunScenario(const std::string &scenario, const fs::path &dataRequest, const fs::path &fixtureSource,
    const fs::path &legacySource)
{
    fs::path fixtureDll;
    const fs::path dataDir = PrepareDataDir(dataRequest, fixtureDll,
        scenario == "legacy" ? fs::path{} : fixtureSource, legacySource, scenario == "enabled");
    if (dataDir.empty())
    {
        return 1;
    }
    const fs::path gameDir = dataDir / "fake_game";
    const fs::path binDir = dataDir / "fake_bin";
    const unsigned long mainThreadId = static_cast<unsigned long>(GetCurrentThreadId());

    const char *configText = "\"allow_untrusted_native_mods\"\t\"1\"\n";
    if (scenario == "disabled")
    {
        configText = "\"native_mods\"\t\"1\"\n";
    }
    else if (scenario == "trusted")
    {
        configText = "\"allow_untrusted_native_mods\"\t\"0\"\n";
    }
    else if (scenario == "all-off")
    {
        configText = "\"native_mods\"\t\"0\"\n\"allow_untrusted_native_mods\"\t\"1\"\n";
    }
    else if (scenario == "invalid-manifest")
    {
        configText = "\"allow_untrusted_native_mods\"\t\"0\"\n";
    }
    if (scenario == "trusted" || scenario == "trusted-off" || scenario == "invalid-manifest")
    {
        const auto dll = ReadFile(fixtureDll);
        unsigned char digest[32];
        if (dll.empty() || mbedtls_sha256(reinterpret_cast<const unsigned char *>(dll.data()), dll.size(), digest, 0) != 0)
        {
            printf("FAIL: cannot hash fixture DLL\n");
            return 1;
        }
        std::string hex;
        for (auto byte : digest)
        {
            constexpr char Hex[] = "0123456789ABCDEF";
            hex += Hex[byte >> 4];
            hex += Hex[byte & 15];
        }
        trustManifestResponse = "{\"sha256\":[\"" + hex + "\"";
        if (scenario == "invalid-manifest") *trustManifestResponse += ",\"not-a-digest\"";
        *trustManifestResponse += "]}";
    }
    if (!WriteFile(dataDir / "config.txt", configText))
    {
        printf("FAIL: cannot write config.txt\n");
        return 1;
    }
    if (scenario == "bad-abi" || scenario == "init-fail")
    {
        if (!WriteFile(dataDir / "native_mods" / "abi_fixture_mode.txt", scenario + "\n"))
        {
            printf("FAIL: cannot write fixture mode\n");
            return 1;
        }
    }

    Platform::SetPaths(binDir.c_str(), gameDir.c_str(), dataDir.c_str());
    Platform::Initialize();
    LoadConfig();
    if (scenario == "trusted-off")
    {
        const auto info = [&]() {
            const auto mods = NativeMods::List(dataDir);
            return std::ranges::any_of(mods, [](const auto &mod) {
                return mod.filename == L"abi_fixture.dll" && mod.trust == NativeMods::Trust::Trusted && mod.enabled;
            });
        };
        CHECK(info(), "trusted-off: launcher lists the trusted DLL as enabled");
        CHECK(NativeMods::SetEnabled(L"abi_fixture.dll", false) && !info(),
            "trusted-off: unchecking the DLL persists");
        CHECK(NativeMods::SetEnabled(L"abi_fixture.dll", true) && info(),
            "trusted-off: checking the DLL again persists");
        CHECK(NativeMods::SetEnabled(L"abi_fixture.dll", false),
            "trusted-off: DLL is switched back off for startup");
    }
    if (scenario == "disabled" || scenario == "invalid-manifest")
    {
        const auto mods = NativeMods::List(dataDir);
        CHECK(!mods.empty() && std::ranges::all_of(mods, [](const auto &mod) {
            return mod.trust == NativeMods::Trust::Unknown;
        }), "unavailable or invalid manifest leaves all DLLs without a trust status");
    }
    NativeMods::Install();

    const fs::path eventsPath = dataDir / "abi_events.txt";
    auto readEvents = [&]() { return Lines(ReadFile(eventsPath)); };
    auto readLog = [&]() { return ReadFile(dataDir / "gc_log.txt"); };

    if (scenario == "trusted-off")
    {
        CHECK(!fs::exists(eventsPath), "trusted-off: trusted DLL did not load");
        CHECK(readLog().find("Native mod skipped (disabled):") != std::string::npos,
            "trusted-off: disabled DLL skip was logged");
        return g_failures == 0 ? 0 : 1;
    }

    if (scenario == "trusted")
    {
        const std::string log = readLog();
        CHECK(NativeMods::IsLoaded("cs2gc_abi_test"), "trusted: fixture loaded from a matching hash");
        CHECK(!fs::exists(dataDir / "native_mods" / "legacy_loaded.txt"),
            "trusted: unknown DLL in the same directory did not run");
        CHECK(log.find("Native mod skipped (untrusted SHA-256):") != std::string::npos,
            "trusted: the unknown DLL skip was logged");
        NativeMods::Shutdown();
        return g_failures == 0 ? 0 : 1;
    }

    if (scenario == "disabled" || scenario == "invalid-manifest" || scenario == "all-off")
    {
        CHECK(!fs::exists(eventsPath), "disabled: ABI fixture must not run init");
        CHECK(!fs::exists(dataDir / "native_mods" / "legacy_loaded.txt"),
            "disabled: legacy DLL must not be loaded");
        const std::string log = readLog();
        if (scenario == "all-off")
        {
            CHECK(trustManifestRequests == 0, "all-off: startup skips native mods and their trust request");
        }
        else
        {
            CHECK(log.find("Native mod skipped (could not verify SHA-256):") != std::string::npos,
                "DLLs are skipped when verification fails and untrusted mods are disabled");
        }
        CHECK(log.find("Loaded native mod") == std::string::npos, "disabled: nothing was loaded");
        return g_failures == 0 ? 0 : 1;
    }

    if (scenario == "bad-abi")
    {
        CHECK(!fs::exists(eventsPath), "bad ABI must be rejected before init");
        const std::string log = readLog();
        CHECK(log.find("Native mod rejected (invalid or incompatible ABI):") != std::string::npos,
            "bad ABI rejection is logged");
        CHECK(log.find("Loaded native mod") == std::string::npos, "bad ABI was not registered");
        return g_failures == 0 ? 0 : 1;
    }

    if (scenario == "init-fail")
    {
        const std::vector<std::string> events = readEvents();
        CHECK(CountPrefix(events, "init host_ok=1") == 1 && FirstWithPrefix(events, "init host_ok=1").find("mode=init-fail")
                != std::string::npos,
            "init failure fixture ran init against a valid host table");
        CHECK(CountPrefix(events, "shutdown ") == 0, "init failure must not call shutdown");
        const std::string log = readLog();
        CHECK(log.find("failed init") != std::string::npos, "init failure is logged");
        CHECK(log.find("Loaded native mod") == std::string::npos, "failed init mod was not registered");
        CHECK(NativeMods::EnqueueBridge(1, "abi.echo", "{}", {}) == 0,
            "rejected mod receives no bridge handling");
        NativeMods::Shutdown();
        CHECK(CountPrefix(readEvents(), "shutdown ") == 0, "shutdown is not called for a rejected mod");
        return g_failures == 0 ? 0 : 1;
    }

    if (scenario == "legacy")
    {
        CHECK(fs::exists(dataDir / "native_mods" / "legacy_loaded.txt"),
            "legacy DLL without the ABI export is still loaded");
        const std::string log = readLog();
        CHECK(log.find("Loaded native mod:") != std::string::npos, "legacy load is logged");
        CHECK(log.find("Loaded native mod '") == std::string::npos, "legacy DLL has no ABI lifecycle");
        NativeMods::Tick();
        NativeMods::Shutdown();
        return g_failures == 0 ? 0 : 1;
    }

    CHECK(scenario == "enabled", "unknown scenario %s", scenario.c_str());
    if (scenario != "enabled")
    {
        return 1;
    }

    // init and host callbacks
    {
        const std::vector<std::string> events = readEvents();
        const std::string init = FirstWithPrefix(events, "init host_ok=1");
        CHECK(!init.empty() && init.find("data_ok=1") != std::string::npos
                && init.find("game_ok=1") != std::string::npos
                && init.find("trunc_ok=1") != std::string::npos
                && init.find("mode=normal") != std::string::npos,
            "init saw a valid host table and queried/truncated both host paths (%s)", init.c_str());
        CHECK(SamePath(fs::path(AfterPrefix(FirstWithPrefix(events, "init_data="), "init_data=")), dataDir),
            "get_data_path returned the data directory");
        CHECK(SamePath(fs::path(AfterPrefix(FirstWithPrefix(events, "init_game="), "init_game=")), gameDir),
            "get_game_path returned the game directory");
        CHECK(CountPrefix(events, "tick ") == 0, "tick does not run during Install");
        const std::string log = readLog();
        CHECK(log.find("Native mod [3]: fixture init") != std::string::npos, "host log callback writes the log");
        CHECK(log.find("Loaded native mod 'cs2gc_abi_test' (ABI 1)") != std::string::npos
                && log.find("Loaded native mod 'cs2gc_abi_test_b' (ABI 1)") != std::string::npos,
            "ABI mods load in sorted order and are logged with id and ABI version");
        CHECK(log.find("Loaded native mod 'cs2gc_abi_test' (ABI 1)")
                < log.find("Loaded native mod 'cs2gc_abi_test_b' (ABI 1)"),
            "mods load in sorted DLL file name order");
    }

    NativeMods::Tick();
    {
        const std::vector<std::string> events = readEvents();
        CHECK(CountPrefix(events, "tick ") == 2, "Tick calls tick for every initialized mod");
        const std::string tick = FirstWithPrefix(events, "tick ");
        CHECK(tick.find("thread=" + std::to_string(mainThreadId)) != std::string::npos,
            "tick runs on the game thread");
    }

    // client worker -> queue -> game thread bridge callback
    {
        int enqueueResult = -999;
        bool sinkCalled = false;
        uint64_t sinkRequestId = 0;
        bool sinkHandled = false;
        bool sinkOk = false;
        std::string sinkResult;
        std::string sinkError;
        unsigned long workerThreadId = 0;
        NativeMods::BridgeResponseSink sink = [&](uint64_t requestId, bool handled, bool ok,
            std::string_view resultJson, std::string_view error) {
            sinkCalled = true;
            sinkRequestId = requestId;
            sinkHandled = handled;
            sinkOk = ok;
            sinkResult.assign(resultJson);
            sinkError.assign(error);
        };

        std::thread worker([&]() {
            workerThreadId = static_cast<unsigned long>(GetCurrentThreadId());
            enqueueResult = NativeMods::EnqueueBridge(42, "abi.echo", "{\"x\":1}", sink);
        });
        worker.join();

        CHECK(enqueueResult == 1, "claimed bridge request is queued");
        CHECK(!sinkCalled, "bridge response waits for the game-thread Tick");
        std::vector<std::string> events = readEvents();
        CHECK(CountPrefix(events, "can method=abi.echo thread=" + std::to_string(workerThreadId)) == 1,
            "can_handle runs on the ClientGC worker thread");
        CHECK(CountPrefix(events, "on_bridge id=42 ") == 0, "on_bridge does not run on the worker thread");

        const size_t linesBeforeTick = events.size();
        NativeMods::Tick();
        events = readEvents();
        CHECK(sinkCalled && sinkRequestId == 42 && sinkHandled && sinkOk && sinkError.empty(),
            "queue drains in Tick and reports a handled success");
        ModLoader::JsonValue root;
        std::string parseError;
        const bool parsed = ModLoader::ParseJson(sinkResult, root, parseError);
        const ModLoader::JsonValue *echo = parsed ? root.Find("echo") : nullptr;
        const ModLoader::JsonValue *x = echo ? echo->Find("x") : nullptr;
        const ModLoader::JsonValue *request = parsed ? root.Find("request") : nullptr;
        CHECK(parsed && echo && x && x->type == ModLoader::JsonValue::Type::Number && x->text == "1"
                && request && request->type == ModLoader::JsonValue::Type::Number && request->text == "42",
            "on_bridge result JSON is passed back to the response sink (%s)", sinkResult.c_str());
        CHECK(events.size() >= linesBeforeTick + 2
                && events[linesBeforeTick].starts_with("on_bridge id=42 method=abi.echo")
                && events[linesBeforeTick].find("thread=" + std::to_string(mainThreadId)) != std::string::npos
                && events[linesBeforeTick + 1].starts_with("tick "),
            "queued on_bridge runs on the game thread before tick (%s)",
            events.size() > linesBeforeTick ? events[linesBeforeTick].c_str() : "");
    }

    // unclaimed request -> event-bus fallback
    {
        bool called = false;
        NativeMods::BridgeResponseSink sink = [&](uint64_t, bool, bool, std::string_view, std::string_view) {
            called = true;
        };
        CHECK(NativeMods::EnqueueBridge(43, "abi.fallback", "{}", sink) == 0,
            "unclaimed method returns 0 for the event-bus fallback");
        CHECK(!called, "unclaimed request is not answered by native mods");
    }

    // multiple mods claim the method: the first declines, the next handles it
    {
        bool called = false;
        bool handled = false;
        bool ok = false;
        std::string result;
        std::string error;
        NativeMods::BridgeResponseSink sink = [&](uint64_t, bool h, bool o,
            std::string_view r, std::string_view e) {
            called = true;
            handled = h;
            ok = o;
            result.assign(r);
            error.assign(e);
        };
        CHECK(NativeMods::EnqueueBridge(47, "abi.multi", "{}", sink) == 1,
            "multi-claimant request is queued");
        NativeMods::Tick();
        CHECK(called && handled && ok && error.empty()
                && result.find("\"second\":true") != std::string::npos,
            "a declining claimant falls through to the next claimant in load order (%s / %s)",
            result.c_str(), error.c_str());
    }

    // claimed error and decline semantics
    {
        bool called = false;
        bool handled = false;
        bool ok = true;
        std::string result;
        std::string error;
        NativeMods::BridgeResponseSink sink = [&](uint64_t, bool h, bool o,
            std::string_view r, std::string_view e) {
            called = true;
            handled = h;
            ok = o;
            result.assign(r);
            error.assign(e);
        };
        CHECK(NativeMods::EnqueueBridge(44, "abi.error", "{}", sink) == 1, "error request is queued");
        NativeMods::Tick();
        CHECK(called && handled && !ok && result.empty()
                && error.find("fixture error: abi.error") != std::string::npos,
            "on_bridge error status is returned with the mod message (%s)", error.c_str());
    }
    {
        bool called = false;
        bool handled = true;
        bool ok = true;
        std::string error;
        NativeMods::BridgeResponseSink sink = [&](uint64_t, bool h, bool o,
            std::string_view, std::string_view e) {
            called = true;
            handled = h;
            ok = o;
            error.assign(e);
        };
        CHECK(NativeMods::EnqueueBridge(45, "abi.decline", "{}", sink) == 1, "declined request is queued");
        NativeMods::Tick();
        CHECK(called && !handled && !ok && error == "native mod declined the request",
            "on_bridge 0 declines the request and fails the bridge call");
    }

    // input limits
    {
        NativeMods::BridgeResponseSink sink = [](uint64_t, bool, bool, std::string_view, std::string_view) {};
        CHECK(NativeMods::EnqueueBridge(46, "", "{}", sink) == -1, "empty method is rejected");
        const std::string longMethod(CSFORGE_NATIVE_V1_METHOD_MAX + 1, 'a');
        CHECK(NativeMods::EnqueueBridge(46, longMethod, "{}", sink) == -1, "too-long method is rejected");
        const char withNul[] = "abi.echo\0x";
        CHECK(NativeMods::EnqueueBridge(46, std::string_view(withNul, sizeof(withNul) - 1), "{}", sink) == -1,
            "method with embedded NUL is rejected");
        const std::string bigParams(CSFORGE_NATIVE_V1_PARAMS_MAX + 1, ' ');
        CHECK(NativeMods::EnqueueBridge(46, "abi.echo", bigParams, sink) == -1,
            "too-large params are rejected");
    }

    // bounded queue and draining
    {
        int responses = 0;
        int okResponses = 0;
        NativeMods::BridgeResponseSink sink = [&](uint64_t, bool handled, bool ok,
            std::string_view result, std::string_view) {
            ++responses;
            if (handled && ok && result.find("\"ok\":true") != std::string_view::npos)
            {
                ++okResponses;
            }
        };
        int queued = 0;
        for (size_t i = 0; i < CSFORGE_NATIVE_V1_QUEUE_CAPACITY; ++i)
        {
            const int rc = NativeMods::EnqueueBridge(1000 + i, "abi.queue", "{}", sink);
            if (rc == 1)
            {
                ++queued;
            }
        }
        CHECK(queued == static_cast<int>(CSFORGE_NATIVE_V1_QUEUE_CAPACITY),
            "all %u queue slots accept requests (%d)", CSFORGE_NATIVE_V1_QUEUE_CAPACITY, queued);
        CHECK(NativeMods::EnqueueBridge(2000, "abi.queue", "{}", sink) == -1,
            "request beyond the queue capacity reports an error");
        CHECK(responses == 0, "queued requests are not answered before Tick");
        NativeMods::Tick();
        CHECK(responses == static_cast<int>(CSFORGE_NATIVE_V1_QUEUE_CAPACITY)
                && okResponses == static_cast<int>(CSFORGE_NATIVE_V1_QUEUE_CAPACITY),
            "Tick drains and answers every queued request (%d/%d)", okResponses, responses);
    }

    // shutdown lifecycle
    {
        NativeMods::Shutdown();
        std::vector<std::string> events = readEvents();
        CHECK(CountPrefix(events, "shutdown ") == 2, "Shutdown calls shutdown once for every mod");
        CHECK(events.back().find("thread=" + std::to_string(mainThreadId)) != std::string::npos,
            "shutdown runs on the game thread");
        const size_t linesAfterShutdown = events.size();
        NativeMods::Shutdown();
        NativeMods::Tick();
        NativeMods::BridgeResponseSink sink = [](uint64_t, bool, bool, std::string_view, std::string_view) {};
        CHECK(NativeMods::EnqueueBridge(3000, "abi.echo", "{}", sink) == -1,
            "no bridge requests are accepted after Shutdown");
        events = readEvents();
        CHECK(events.size() == linesAfterShutdown, "no callbacks run after Shutdown");
        const std::string log = readLog();
        CHECK(log.find("Stopped native mod 'cs2gc_abi_test'") != std::string::npos
                && log.find("Stopped native mod 'cs2gc_abi_test_b'") != std::string::npos,
            "shutdown is logged for every mod");
    }

    return g_failures == 0 ? 0 : 1;
}
#endif
} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t **argv)
{
    if (argc < 4)
    {
        printf("usage: cs2_gc_native_abi_test <enabled|disabled|bad-abi|init-fail|legacy|trusted|trusted-off|invalid-manifest|all-off> "
            "<new data dir> <fixture.dll> [legacy.dll]\n");
        return 2;
    }
    if (csforge_native_abi_c_check() <= 0)
    {
        printf("FAIL: C header check\n");
        return 1;
    }
    const std::string scenario = fs::path(argv[1]).string();
    const fs::path dataDir = argv[2];
    const fs::path fixture = argv[3];
    const fs::path legacy = argc >= 5 ? fs::path(argv[4]) : fs::path{};
    return RunScenario(scenario, dataDir, fixture, legacy);
}
#else
int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    if (csforge_native_abi_c_check() <= 0)
    {
        printf("FAIL: C header check\n");
        return 1;
    }
    printf("native ABI host tests are Windows-only; C header check passed\n");
    return 0;
}
#endif
