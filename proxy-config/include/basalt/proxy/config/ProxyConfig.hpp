#pragma once

#include <basalt/proxy/config/AntibotConfig.hpp>
#include <basalt/wire/auth/forwarding/ProxyForwarding.hpp>
#include <basalt/wire/common/JavaChoice.hpp>
#include <basalt/wire/common/logging/LogLevel.hpp>
#include <basalt/wire/config/AnimationsConfig.hpp>
#include <basalt/wire/config/CommandsConfig.hpp>
#include <basalt/wire/config/ConfigDirectory.hpp>
#include <basalt/wire/config/MessageCatalog.hpp>
#include <basalt/wire/config/Permissions.hpp>
#include <basalt/wire/config/ServerListConfig.hpp>
#include <basalt/wire/config/UiConfigs.hpp>
#include <basalt/wire/protocol/PacketNames.hpp>

#include <cstddef>
#include <cstdint>
#include <expected>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace basalt::wire::common::toml {
class TomlTable;
}

namespace basalt::proxy::config {

enum class TranslationMode { Auto, Proxy, Server, Off };
enum class ColorMode { Auto, Always, Never };

struct NetworkConfig {
    std::string bind = "0.0.0.0";
    std::uint16_t port = 25565;
    bool dualStack = false;
    bool onlineMode = true;
    bool acceptTransfers = false;
    bool preventClientProxyConnections = false;
    std::int32_t compressionThreshold = 256;
    bool proxyProtocol = false;
    std::vector<std::string> proxyProtocolTrusted;
    std::int32_t connectionThrottleMs = 0;
    std::int32_t maxConnectionsPerAddress = 0;
    std::int32_t maxJoinsPerTick = 0;

    friend bool operator==(const NetworkConfig&, const NetworkConfig&) = default;
};

struct GeneralConfig {
    std::string brand;
    std::vector<std::string> startupCommands;
    std::string usernamePattern;
    bool enforceSecureProfile = true;

    friend bool operator==(const GeneralConfig&, const GeneralConfig&) = default;
};

struct QueryConfig {
    bool enabled = false;
    std::uint16_t port = 25565;

    friend bool operator==(const QueryConfig&, const QueryConfig&) = default;
};

struct PacketRule {
    enum class Action : std::uint8_t { kDrop, kKick };

    std::string name;
    wire::protocol::packetNames::Address address;
    std::int32_t maxPerSecond = 0;
    Action action = Action::kDrop;

    friend bool operator==(const PacketRule&, const PacketRule&) = default;
};

struct LimitsConfig {
    std::int32_t packetRateLimit = 0;
    std::vector<PacketRule> packetRules;
    std::int32_t chatSpamThresholdSeconds = 10;
    std::int32_t commandSpamThresholdSeconds = 10;
    std::vector<std::string> spamExcludedCommands;

    friend bool operator==(const LimitsConfig&, const LimitsConfig&) = default;
};

struct RuntimeConfig {
    std::size_t ioLoops = 0;
    std::size_t workers = 4;
    std::size_t maxSessions = 4096;
    std::size_t maxPendingWork = 256;
    std::size_t maxBufferedBytes = 256 * 1024 * 1024;
    std::size_t sessionBufferBytes = 16 * 1024 * 1024;
    std::size_t highWaterBytes = 4 * 1024 * 1024;
    std::size_t lowWaterBytes = 2 * 1024 * 1024;
    std::uint32_t handshakeTimeoutMs = 10000;
    std::uint32_t loginTimeoutMs = 30000;
    std::uint32_t connectTimeoutMs = 10000;
    std::uint32_t readTimeoutMs = 30000;
    std::uint32_t writeTimeoutMs = 10000;
    bool updateChecker = true;

    friend bool operator==(const RuntimeConfig&, const RuntimeConfig&) = default;
};

struct AdmissionConfig {
    std::uint32_t globalRate = 5000;
    std::uint32_t globalBurst = 10000;
    std::uint32_t statusRate = 2000;
    std::uint32_t statusBurst = 4000;
    std::uint32_t originRate = 10;
    std::uint32_t originBurst = 20;
    std::size_t maxOrigins = 65536;
    std::uint32_t originExpiryMs = 60000;

    friend bool operator==(const AdmissionConfig&, const AdmissionConfig&) = default;
};

struct ForwardingConfig {
    std::string proxyId = "proxy";
    std::string keyFile = ".basalt/forwarding.key";

    friend bool operator==(const ForwardingConfig&, const ForwardingConfig&) = default;
};

struct LoggingConfig {
    wire::common::LogLevel level = wire::common::LogLevel::Info;
    bool file = true;
    std::int32_t keepDays = 14;
    ColorMode color = ColorMode::Auto;

    friend bool operator==(const LoggingConfig&, const LoggingConfig&) = default;
};

enum class JavaPlatform : std::uint8_t { kVelocity, kBungee };

struct PluginsConfig {
    static constexpr std::string_view kDirectory = "plugins";
    /// Plugin data shares the players database, as on Basalt Server.
    static constexpr std::string_view kDatabase = ".basalt/players.db";

    bool enabled = true;
    std::size_t queueSize = 256;
    /// Plugin id to the permissions the operator grants it beyond its capabilities: commands, network, packets.
    std::map<std::string, std::vector<std::string>> allow;
    /// Packets larger than this go past plugin packet listeners untouched.
    std::size_t packetMaxKib = 256;
    /// How long a relayed packet waits for the plugin thread, and how long its listener may run.
    std::int64_t packetTimeoutMs = 25;
    std::int64_t luaInstructionsPerTurn = 250000;
    wire::common::JavaChoice java;
    /// Where `/plugins install` downloads from. Empty turns those commands off.
    std::string marketplace = "https://basaltmc.org";
    /// A file with the CA to trust for the marketplace, for one behind a private authority.
    std::string marketplaceCaFile;
    /// Plugin id (or jar file name) to the facade that loads a jar carrying both Java descriptors; Velocity otherwise.
    std::map<std::string, JavaPlatform, std::less<>> javaPlatform;

    friend bool operator==(const PluginsConfig&, const PluginsConfig&) = default;
};

enum class BedrockTransport : std::uint8_t { kBoth, kNetherNet, kRakNet };

struct BedrockConfig {
    bool enabled = false;
    std::uint16_t port = 19132;
    BedrockTransport transport = BedrockTransport::kBoth;
    std::uint16_t nethernetPort = 0;
    std::string advertiseAddress;
    std::string language;
    bool delegate = false;

    friend bool operator==(const BedrockConfig&, const BedrockConfig&) = default;
};

struct AccessConfig {
    bool whitelist = false;
    bool enforceWhitelist = false;

    friend bool operator==(const AccessConfig&, const AccessConfig&) = default;
};

struct ReloadConfig {
    bool watchFiles = false;
    std::uint32_t intervalMs = 2000;

    friend bool operator==(const ReloadConfig&, const ReloadConfig&) = default;
};

struct BackendConfig {
    bool bungeeMessages = false;
    std::string name;
    std::string host;
    std::uint16_t port = 25566;
    /// The backend's protocol, or kClientProtocol when it speaks whatever version the player connects with.
    std::int32_t protocol = 779;
    static constexpr std::int32_t kClientProtocol = 0;
    /// Set by protocol = "auto": the proxy translates the clients this backend cannot take through a login query.
    bool automatic = false;
    wire::auth::forwarding::ForwardingMode forwarding = wire::auth::forwarding::ForwardingMode::None;
    std::string secret;
    std::string propertyName{wire::auth::forwarding::ProxyForwarding::kSafeNetProperty};
};

enum class HealthMode : std::uint8_t { kTcp, kStatus };

struct HealthConfig {
    bool enabled = false;
    HealthMode mode = HealthMode::kTcp;
    std::uint32_t intervalSeconds = 10;
    std::uint32_t timeoutMs = 1500;
    std::uint32_t failuresBeforeDown = 2;

    friend bool operator==(const HealthConfig&, const HealthConfig&) = default;
};

struct StatusRelayConfig {
    std::uint32_t ttlMs = 5000;
    std::uint32_t timeoutMs = 1500;

    friend bool operator==(const StatusRelayConfig&, const StatusRelayConfig&) = default;
};

struct ServerGroup {
    std::string name;
    std::vector<std::string> servers;
};

struct HostRoute {
    std::string host;
    std::vector<std::string> backends;
};

/// Either option runs the proxy under a supervising process that owns the public port.
struct LifecycleConfig {
    bool restartOnCrash = true;
    bool keepPlayers = true;

    friend bool operator==(const LifecycleConfig&, const LifecycleConfig&) = default;
};

struct ProxyConfig {
    LifecycleConfig lifecycle;
    NetworkConfig network;
    GeneralConfig general;
    QueryConfig query;
    LimitsConfig limits;
    AntibotConfig antibot;
    RuntimeConfig runtime;
    AdmissionConfig admission;
    ForwardingConfig forwarding;
    LoggingConfig logging;
    PluginsConfig plugins;
    BedrockConfig bedrock;
    ReloadConfig reload;
    AccessConfig access;
    HealthConfig health;
    StatusRelayConfig statusRelay;
    TranslationMode translation = TranslationMode::Auto;
    std::vector<BackendConfig> backends;
    std::vector<std::string> defaultRoute;
    std::vector<HostRoute> forcedHosts;
    std::vector<ServerGroup> serverGroups;
};

[[nodiscard]] std::expected<ProxyConfig, std::string> fromToml(const wire::common::toml::TomlTable& proxy,
                                                               const wire::common::toml::TomlTable& servers,
                                                               std::string_view directory,
                                                               const wire::common::toml::TomlTable* limits = nullptr,
                                                               const wire::common::toml::TomlTable* antibot = nullptr);
[[nodiscard]] std::expected<ProxyConfig, std::string> load(std::string_view directory);
[[nodiscard]] std::expected<ProxyConfig, std::string> peek(std::string_view directory);

[[nodiscard]] wire::config::ConfigDirectory configDirectory(std::string_view directory);

/// A groups.toml, commands.toml or messages.toml with its built-in defaults filled in where the file says nothing.
[[nodiscard]] std::expected<wire::config::GroupsConfig, std::string> loadGroups(std::string_view directory);
[[nodiscard]] std::expected<wire::config::CommandsConfig, std::string> loadCommands(std::string_view directory);

class MessageSet {
public:
    MessageSet() = default;

    MessageSet(wire::config::MessageCatalog custom, wire::config::MessageCatalog defaults)
        : custom_(std::move(custom)), defaults_(std::move(defaults)) {}

    /// The operator's text, or the shipped one; empty only for a key that does not exist.
    [[nodiscard]] std::string text(std::string_view section, std::string_view key) const;

private:
    wire::config::MessageCatalog custom_;
    wire::config::MessageCatalog defaults_;
};

[[nodiscard]] std::expected<MessageSet, std::string> loadMessages(std::string_view directory);

[[nodiscard]] std::expected<wire::config::ServerListConfig, std::string> loadServerList(std::string_view directory);

/// tab_list.toml, boss_bar.toml, scoreboard.toml and animations.toml, read together so a reload swaps all or none.
struct UiConfig : wire::config::UiConfigs {
    wire::config::AnimationsConfig animations;
};

[[nodiscard]] std::expected<UiConfig, std::string> loadUi(std::string_view directory);

} // namespace basalt::proxy::config
