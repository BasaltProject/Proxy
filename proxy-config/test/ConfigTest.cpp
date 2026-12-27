#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <basalt/proxy/config/ConfigDefaults.hpp>
#include <basalt/proxy/config/ProxyConfig.hpp>
#include <basalt/proxy/config/RemoteConfig.hpp>
#include <basalt/wire/common/toml/Toml.hpp>
#include <basalt/wire/io/FileIO.hpp>

#include <doctest.h>

#include <string>

using namespace basalt::proxy::config;
namespace toml = basalt::wire::common::toml;

namespace {
std::expected<ProxyConfig, std::string> decode(std::string_view proxy, std::string_view servers = kServersDefaultToml,
                                               std::string_view limits = kLimitsDefaultToml) {
    auto p = toml::parse(proxy);
    auto b = toml::parse(servers);
    auto l = toml::parse(limits);
    if (!p || !b || !l)
        return std::unexpected("synthetic fixture did not parse");
    return fromToml(*p, *b, "config", &*l);
}
} // namespace

TEST_CASE("commented defaults produce online authentication, bounded owners "
          "and explicit server identity") {
    const auto defaults = decode(kProxyDefaultToml);
    REQUIRE(defaults);
    CHECK(defaults->network.onlineMode);
    CHECK_FALSE(defaults->network.acceptTransfers);
    CHECK(defaults->runtime.ioLoops == 0);
    CHECK(defaults->runtime.maxBufferedBytes >= defaults->runtime.sessionBufferBytes);
    CHECK(defaults->runtime.updateChecker);
    CHECK(defaults->translation == TranslationMode::Auto);
    REQUIRE(defaults->backends.size() == 1);
    CHECK(defaults->backends.front().forwarding == basalt::wire::auth::forwarding::ForwardingMode::None);
    CHECK_FALSE(defaults->backends.front().bungeeMessages);
    CHECK(defaults->defaultRoute == std::vector<std::string>{"lobby"});

    const auto disabledUpdateCheck = decode("[runtime]\nupdate-checker = false");
    REQUIRE(disabledUpdateCheck);
    CHECK_FALSE(disabledUpdateCheck->runtime.updateChecker);
}

TEST_CASE("peeking reads the settings a start would use and writes nothing") {
    const std::string directory = "test-data/config-peek";
    const auto config = peek(directory);
    REQUIRE(config);
    CHECK(config->network.port == 25565);
    CHECK_FALSE(basalt::wire::io::fileIO::exists(directory));
}

TEST_CASE("invalid network and resource policy fails before opening sockets") {
    for (auto document : {"[network]\nport = -1",
                          "[network]\nport = 65536",
                          "[network]\nport = true",
                          "[network]\nonline-mode = 'false'",
                          "[network]\nbind = 'hostname.test'",
                          "[network]\ndual-stack = true",
                          "[network]\nonline_mod = false",
                          "[runtime]\nio-loops = 65",
                          "[runtime]\nworkers = 65",
                          "[runtime]\nmax-buffered-bytes = 4096",
                          "[runtime]\nlow-water-bytes = 4194304",
                          "[runtime]\nlogin-timeout-ms = 0",
                          "[runtime]\nupdate-checker = 'false'",
                          "[admission]\nmax-origins = -1",
                          "[translation]\nmode = 'backend'",
                          "network = false",
                          "[network]\nproxy-protocol = true",
                          "[network]\nproxy-protocol-trusted = ['not an address']",
                          "[general]\nusername-pattern = '['",
                          "[query]\nport = 0",
                          "[plugins.allow]\nx = ['fly']"}) {
        CAPTURE(document);
        const auto result = decode(document);
        REQUIRE_FALSE(result);
        CHECK(result.error().starts_with("config/proxy.toml:"));
    }
}

TEST_CASE("routes preserve fallback order and normalize virtual hosts across "
          "mixed server versions") {
    const auto result = decode("[network]\nbind = '::'\ndual-stack = "
                               "true\n[translation]\nmode = 'proxy'",
                               R"(
[routing]
try = ['old', 'new']
[forced-hosts]
"PLAY.Example.test." = ['new', 'old']
[servers.old]
host = '::1'
protocol = 47
forwarding = 'bungeecord'
[servers.new]
host = '127.0.0.1'
protocol = 777
forwarding = 'velocity'
secret = 'synthetic-secret'
)");
    REQUIRE(result);
    CHECK(result->network.dualStack);
    CHECK(result->translation == TranslationMode::Proxy);
    CHECK(result->defaultRoute == std::vector<std::string>{"old", "new"});
    REQUIRE(result->forcedHosts.size() == 1);
    CHECK(result->forcedHosts.front().host == "play.example.test");
    CHECK(result->forcedHosts.front().backends == std::vector<std::string>{"new", "old"});
}

TEST_CASE("protocol auto lets a Basalt server translate and keeps the proxy translating for the others") {
    const auto result = decode("", R"(
[routing]
try = ['basalt', 'other']
[servers.basalt]
host = '127.0.0.1'
protocol = 'auto'
forwarding = 'basalt'
[servers.other]
host = '127.0.0.2'
protocol = 'auto'
forwarding = 'velocity'
secret = 'synthetic-secret'
)");
    REQUIRE(result);
    CHECK(result->backends[0].protocol == BackendConfig::kClientProtocol);
    CHECK(result->backends[1].protocol == BackendConfig{}.protocol);
}

TEST_CASE("the shipped groups and commands files parse and keep the default and operator groups") {
    const auto groups = toml::parse(kGroupsDefaultToml);
    REQUIRE(groups);
    const auto parsed = basalt::wire::config::GroupsConfig::parse(*groups, "groups.toml");
    REQUIRE(parsed);
    CHECK(parsed->resolve(std::nullopt, "basalt.command.server"));
    CHECK_FALSE(parsed->resolve(std::nullopt, "basalt.command.ban"));
    CHECK(parsed->resolve(parsed->operatorGroup().name, "basalt.command.ban"));

    const auto commands = toml::parse(kCommandsDefaultToml);
    REQUIRE(commands);
    CHECK(basalt::wire::config::CommandsConfig::parse(*commands, "commands.toml"));
}
