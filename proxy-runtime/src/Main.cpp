#include "AccessControl.hpp"
#include "BackendRoutes.hpp"
#include "BedrockStatus.hpp"
#include "BuiltinCommands.hpp"
#include "CommandService.hpp"
#include "Console.hpp"
#include "ForwardingKey.hpp"
#include "MainPlugins.hpp"
#include "Messages.hpp"
#include "NativeForwarding.hpp"
#include "OnlineRoster.hpp"
#include "PermissionService.hpp"
#include "PlayerDirectory.hpp"
#include "ServerListService.hpp"
#include "UiService.hpp"
#include "bedrock/BedrockLanguage.hpp"

#include <basalt/proxy/config/ProxyConfig.hpp>
#include <basalt/proxy/config/RemoteConfig.hpp>
#include <basalt/proxy/plugins/PluginHost.hpp>
#include <basalt/proxy/remote/RemoteApi.hpp>
#include <basalt/proxy/runtime/BuildInfo.hpp>
#include <basalt/proxy/runtime/Cli.hpp>
#include <basalt/proxy/runtime/CommandDispatcher.hpp>
#include <basalt/proxy/runtime/ProxyRuntime.hpp>
#include <basalt/wire/common/logging/LogOutput.hpp>
#include <basalt/wire/common/logging/Logger.hpp>
#include <basalt/wire/common/logging/Panic.hpp>
#include <basalt/wire/config/BasicPlaceholders.hpp>
#include <basalt/wire/holder/Host.hpp>
#include <basalt/wire/holder/Supervisor.hpp>
#include <basalt/wire/io/ByteBuffer.hpp>
#include <basalt/wire/io/LogFile.hpp>
#include <basalt/wire/io/Platform.hpp>

#include <cstdlib>
#if defined(BASALT_HAS_JAVA)
#include <basalt/wire/java/JavaMachine.hpp>
#endif
#include <basalt/wire/plugins/PacketNaming.hpp>
#include <basalt/wire/plugins/PacketRegistry.hpp>
#include <basalt/wire/protocol/PacketNames.hpp>
#include <basalt/wire/protocol/play/ChatPackets.hpp>
#include <basalt/wire/protocol/play/CommandPackets.hpp>
#include <basalt/wire/remote/ApiToken.hpp>
#include <basalt/wire/remote/QueryServer.hpp>
#include <basalt/wire/remote/UpdateChecker.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif
#include <cstdio>
#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace basalt;
using namespace basalt::proxy::runtime;

namespace {

/// Stable, so orchestrators and scripts can tell a bad command line from a crash.
constexpr int kUsageExitCode = 2;

constexpr wire::remote::updateChecker::Product kUpdateProduct{
    .name = "Basalt Proxy", .repository = "Proxy", .assetPrefix = "BasaltProxy-"};

constexpr std::string_view kIssuesUrl = "https://github.com/BasaltProject/Proxy/issues";

static_assert(std::atomic<bool>::is_always_lock_free);
std::atomic<bool> signalStop{false};
std::atomic<bool> signalReload{false};

void stopSignal(int) { signalStop.store(true, std::memory_order_relaxed); }

#if !defined(_WIN32)
void reloadSignal(int) { signalReload.store(true, std::memory_order_relaxed); }
#endif

// Raw string, deliberately unindented: leading spaces in the art are significant.
constexpr std::string_view kBanner = R"(
  ____                  _ _     _____
 |  _ \                | | |   |  __ \
 | |_) | __ _ ___  __ _| | |_  | |__) | __ _____  ___   _
 |  _ < / _` / __|/ _` | | __| |  ___/ '__/ _ \ \/ / | | |
 | |_) | (_| \__ \ (_| | | |_  | |   | | | (_) >  <| |_| |
 |____/ \__,_|___/\__,_|_|\__| |_|   |_|  \___/_/\_\\__, |
                                                     __/ |
                                                    |___/
)";

int runAgain(char** argv) {
    std::fflush(nullptr);
#if defined(_WIN32)
    const auto status = _spawnvp(_P_WAIT, argv[0], argv);
    return status < 0 ? 1 : static_cast<int>(status);
#else
    execvp(argv[0], argv);
    wire::common::Logger{"Proxy"}.error([] { return std::string{"Could not start the proxy again."}; });
    return 1;
#endif
}

void applyLogging(const proxy::config::ProxyConfig& configuration) {
    wire::common::Logger::setDefaultMinLevel(configuration.logging.level);
    switch (configuration.logging.color) {
    case proxy::config::ColorMode::Always:
        wire::common::logOutput::setUseColor(true);
        break;
    case proxy::config::ColorMode::Never:
        wire::common::logOutput::setUseColor(false);
        break;
    case proxy::config::ColorMode::Auto:
        break;
    }
}

int run(const cliCommand::Run& command, const std::vector<std::string>& arguments, std::atomic<bool>& restart) {
    // Escape codes are a terminal affordance; piped or redirected output gets none.
    wire::common::logOutput::setUseColor(wire::io::isConsoleInteractive());
    const auto holder = wire::holder::Host::fromEnvironment();
    if (!holder && wire::holder::supervisionSupported()) {
        const auto boot = proxy::config::peek(command.configDirectory);
        if (boot && (boot->lifecycle.restartOnCrash || boot->lifecycle.keepPlayers)) {
            applyLogging(*boot);
            return wire::holder::supervise({.bind = boot->network.bind,
                                            .port = boot->network.port,
                                            .dualStack = boot->network.dualStack,
                                            .keepPlayers = boot->lifecycle.keepPlayers,
                                            .restartOnCrash = boot->lifecycle.restartOnCrash,
                                            .command = arguments});
        }
    }
    std::puts(std::string{kBanner}.c_str());
    std::puts(cli::versionLine().c_str());

    wire::common::Logger logger{"Proxy"};
    logger.info([&command] { return "Reading configuration from " + command.configDirectory + "."; });
    const auto configuration = proxy::config::load(command.configDirectory);
    if (!configuration) {
        logger.error([&configuration] { return configuration.error(); });
        return 1;
    }
    const auto remoteConfiguration = proxy::config::loadRemote(command.configDirectory);
    if (!remoteConfiguration) {
        logger.error([&remoteConfiguration] { return remoteConfiguration.error(); });
        return 1;
    }
    applyLogging(*configuration);
    logger.setMinLevel(configuration->logging.level);
    if (configuration->logging.file)
        static_cast<void>(
            wire::io::logFile::install("./.basalt/logs", configuration->logging.keepDays, cli::versionLine()));
    logger.info([&configuration] {
        return "Configuration validated: " + std::to_string(configuration->backends.size()) + " server(s).";
    });
    std::atomic<proxy::plugins::PluginHost*> pluginHost{nullptr};
    std::atomic<detail::BedrockStatus*> bedrockPlayers{nullptr};
    std::atomic<ProxyRuntime*> runtimeRef{nullptr};
    auto players = detail::PlayerDirectory::open(std::string{proxy::config::PluginsConfig::kDatabase});
    if (!players) {
        logger.error([&players] { return players.error(); });
        return 1;
    }
    auto serverList = detail::ServerListService::create(
        command.configDirectory, {.slots = static_cast<std::int32_t>(configuration->runtime.maxSessions),
                                  .players = players->get(),
                                  .relay = [&runtimeRef](std::string_view source, std::string_view host) {
                                      auto* live = runtimeRef.load(std::memory_order_acquire);
                                      return live != nullptr ? live->relayStatus(source, host) : std::nullopt;
                                  }});
    if (!serverList) {
        logger.error([&serverList] { return serverList.error(); });
        return 1;
    }
    auto ui = detail::UiService::create(command.configDirectory, (*serverList)->placeholders());
    if (!ui) {
        logger.error([&ui] { return ui.error(); });
        return 1;
    }
    (*serverList)->setLoading(true);
    auto groups = proxy::config::loadGroups(command.configDirectory);
    auto commandsConfig = proxy::config::loadCommands(command.configDirectory);
    auto messageSet = proxy::config::loadMessages(command.configDirectory);
    for (const std::string* problem :
         {groups ? nullptr : &groups.error(), commandsConfig ? nullptr : &commandsConfig.error(),
          messageSet ? nullptr : &messageSet.error()}) {
        if (problem != nullptr) {
            logger.error([problem] { return *problem; });
            return 1;
        }
    }
    detail::OnlineRoster roster;
    detail::PermissionService permissions{**players, std::move(*groups), roster};
    detail::Messages messages{
        std::move(*messageSet),
        wire::config::BasicFacts{
            .versionName = std::string{buildInfo::kMinecraftVersion},
            .protocolVersion = buildInfo::kProtocolVersion,
            .online = [&runtimeRef]() -> std::int32_t {
                auto* live = runtimeRef.load(std::memory_order_acquire);
                return live != nullptr ? static_cast<std::int32_t>(live->sessionCount()) : 0;
            },
            .maxPlayers = [slots = static_cast<std::int32_t>(configuration->runtime.maxSessions)] { return slots; }}};
    detail::AccessControl access{**players, permissions, messages, configuration->access.whitelist};
    std::atomic<bool> enforceWhitelist{configuration->access.enforceWhitelist};
    bool whitelistSetting = configuration->access.whitelist;
    const auto tellPlayer = [&runtimeRef, &bedrockPlayers](std::string_view player, std::string_view text) {
        if (auto* live = runtimeRef.load(std::memory_order_acquire))
            static_cast<void>(live->tellPlayer(player, text));
        if (auto* bedrockSide = bedrockPlayers.load(std::memory_order_acquire))
            bedrockSide->tell(player, text);
    };
    const auto kickPlayer = [&runtimeRef, &bedrockPlayers](std::string_view player, std::string_view reason) {
        if (auto* live = runtimeRef.load(std::memory_order_acquire))
            static_cast<void>(live->kickPlayer(player, reason));
        if (auto* bedrockSide = bedrockPlayers.load(std::memory_order_acquire))
            bedrockSide->kick(player, reason);
    };
    const auto backendNames = [&runtimeRef]() -> std::vector<std::string> {
        auto* live = runtimeRef.load(std::memory_order_acquire);
        return live != nullptr ? live->backendNames() : std::vector<std::string>{};
    };
    CommandDispatcher dispatcher{
        [&permissions](const CommandSource& source, std::string_view node) { return permissions.has(source, node); },
        CommandSuggestions{[&roster] {
                               std::vector<std::string> names;
                               for (const auto& entry : roster.all())
                                   names.push_back(entry.name);
                               return names;
                           },
                           backendNames, [&permissions] { return permissions.groupNames(); }}};
    dispatcher.renderCustomWith([&messages](std::string_view text) { return messages.fill(text); });
    dispatcher.configure(std::make_shared<const wire::config::CommandsConfig>(std::move(*commandsConfig)));
    // Declared before the commands that use it, and closed below before the plugins go away.
    std::unique_ptr<wire::market::MarketDesk> market;
    if (configuration->plugins.enabled && !configuration->plugins.marketplace.empty())
        market = detail::makeMarketDesk(configuration->plugins, pluginHost);
    detail::CommandService commandService{dispatcher, messages};
    commandService.consoleFallback([&pluginHost](std::string_view line) {
        auto* host = pluginHost.load(std::memory_order_acquire);
        return host != nullptr && host->command(line);
    });
    const wire::common::Logger consoleLogger{"Console"};
    const CommandSource consoleSource{"CONSOLE", true, [&consoleLogger](std::string_view miniMessage) {
                                          consoleLogger.info([&] { return detail::Messages::plain(miniMessage); });
                                      }};
    const auto playerSource = [&tellPlayer](std::string_view name) {
        return CommandSource{
            std::string{name}, false,
            [&tellPlayer, player = std::string{name}](std::string_view text) { tellPlayer(player, text); }};
    };
    std::stop_source stopping;
    RuntimeServices services;
    std::shared_ptr<wire::plugins::PacketRegistry> packetRegistry;
    if (configuration->plugins.enabled) {
        packetRegistry = std::make_shared<wire::plugins::PacketRegistry>(
            [&pluginHost](const void* owner, std::int64_t token, wire::plugins::PluginPacket& packet) {
                auto* host = pluginHost.load(std::memory_order_acquire);
                return host == nullptr || host->deliverPacket(owner, token, packet);
            },
            [](const wire::plugins::PacketAddress& address) { return wire::plugins::packetNaming::of(address); });
        services.packets = packetRegistry;
        services.packetMaxBytes = configuration->plugins.packetMaxKib * 1024;
    }

    struct StatusCache {
        std::mutex mutex;
        std::unordered_map<
            std::string, std::pair<std::chrono::steady_clock::time_point, wire::protocol::status::ServerStatusPayload>>
            entries;
    };

    auto statusCache = std::make_shared<StatusCache>();
    services.status = [&serverList, &runtimeRef, statusCache](std::int32_t protocol, std::string_view host,
                                                              std::string_view address) {
        auto* live = runtimeRef.load(std::memory_order_acquire);
        const auto ttl = live != nullptr ? live->statusCacheMs() : 0;
        if (ttl <= 0)
            return (*serverList)->statusFor(protocol, host, address);
        const auto now = std::chrono::steady_clock::now();
        const std::string key = std::to_string(protocol) + '|' + std::string{host} + '|' + std::string{address};
        {
            const std::lock_guard lock{statusCache->mutex};
            if (const auto found = statusCache->entries.find(key);
                found != statusCache->entries.end() && now - found->second.first < std::chrono::milliseconds{ttl})
                return found->second.second;
        }
        auto fresh = (*serverList)->statusFor(protocol, host, address);
        const std::lock_guard lock{statusCache->mutex};
        if (statusCache->entries.size() >= 4096)
            statusCache->entries.clear();
        statusCache->entries[key] = {now, fresh};
        return fresh;
    };
    const auto playerCommandSpecs = [&dispatcher, playerSource](std::string_view player) {
        return dispatcher.specs(playerSource(player));
    };
    const auto playerCommand = [&commandService, playerSource](std::string_view player, std::string_view line) {
        return commandService.submit(playerSource(player), std::string{line});
    };
    services.playerCommandSpecs = playerCommandSpecs;
    services.playerCommand = playerCommand;
    services.commandSuggestions = [&dispatcher,
                                   playerSource](std::string_view player,
                                                 std::string_view line) -> std::optional<std::vector<std::string>> {
        const CommandSource source = playerSource(player);
        if (!dispatcher.available(source, line))
            return std::nullopt;
        return dispatcher.suggest(source, line);
    };
    services.isOperator = [&permissions](std::string_view player) { return permissions.isOperator(player); };
    services.verifiedLoad = [&players](std::size_t limit) {
        std::vector<VerifiedRecord> records;
        const auto now =
            std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch());
        for (auto& row : (*players)->loadVerified(now.count(), static_cast<std::int32_t>(limit)))
            records.push_back({std::move(row.name), std::move(row.origin), row.expiresAtEpochSeconds});
        return records;
    };
    services.verifiedSave = [&players](std::string_view name, std::string_view origin, std::int64_t expires) {
        (*players)->saveVerified(std::string{name}, std::string{origin}, expires);
    };
    services.verifiedErase = [&players](std::string_view name) { (*players)->eraseVerified(std::string{name}); };
    services.verifiedPurge = [&players](std::int64_t now, std::int32_t batch, std::size_t keep) {
        (*players)->purgeVerified(now, batch, keep);
    };
    services.kickText = [&messages](std::string_view key, const MessageArgs& args) { return messages.kick(key, args); };
    services.playerChat = [&pluginHost](std::string_view player, std::string_view message) {
        if (auto* host = pluginHost.load(std::memory_order_acquire))
            host->post({PlayerEventKind::kChat, std::string{player}, {}, {}, std::string{message}});
    };
    services.playerKick = [&pluginHost](std::string_view player, std::string_view reason) {
        if (auto* host = pluginHost.load(std::memory_order_acquire))
            host->post({PlayerEventKind::kKick, std::string{player}, {}, {}, std::string{reason}});
    };
    services.statusPing = [&pluginHost](std::string_view host, std::int32_t protocol) {
        if (auto* host_ = pluginHost.load(std::memory_order_acquire))
            host_->post({PlayerEventKind::kPing, {}, std::string{host}, {}, std::to_string(protocol)});
    };
    const auto loginGate = [&](std::string_view player, std::string_view uuid,
                               std::string_view address) -> std::optional<std::string> {
        (*players)->post([&players, &permissions, &serverList, player = std::string{player}, uuid = std::string{uuid},
                          address = std::string{address}] {
            (*players)->recordLogin(
                uuid, player, (*serverList)->rememberIp() ? std::optional<std::string_view>{address} : std::nullopt);
            permissions.onLogin(uuid, player);
        });
        if (auto turnedAway = access.check(player, uuid, address))
            return turnedAway;
        if (auto* host = pluginHost.load(std::memory_order_acquire))
            host->post({PlayerEventKind::kLogin, std::string{player}, {}, std::string{uuid}, {}});
        return std::nullopt;
    };
    services.playerLogin = loginGate;
    services.uiConfigs = [&ui] { return (*ui)->panels(); };
    services.placeholders = &(*serverList)->placeholders();
    services.loadingMessage = [&serverList]() -> std::optional<std::string> {
        if ((*serverList)->isLoading())
            return std::string{"<red>The proxy is loading, please wait</red>"};
        return std::nullopt;
    };
    services.playerEvents = [&pluginHost, &roster, &serverList, &runtimeRef](PlayerEvent event) {
        if (event.kind == PlayerEventKind::kAntibot && event.backend.starts_with("attack_"))
            if (auto* live = runtimeRef.load(std::memory_order_acquire))
                live->notifyOperators(event.backend == "attack_started" ? "<red>[Antibot] Attack mode on.</red>"
                                                                        : "<green>[Antibot] Attack mode off.</green>");
        roster.apply(event);
        if (event.kind == PlayerEventKind::kJoin)
            (*serverList)->playerJoined(event.uuid, event.player);
        else if (event.kind == PlayerEventKind::kLeave)
            (*serverList)->playerLeft(event.uuid);
        if (auto* host = pluginHost.load(std::memory_order_acquire))
            host->post(std::move(event));
    };
    services.pluginMessage = [&pluginHost](std::string_view player, std::string_view channel,
                                           std::span<const std::uint8_t> data, bool fromBackend) {
        auto* host = pluginHost.load(std::memory_order_acquire);
        return host != nullptr && host->message(player, channel, data, fromBackend);
    };
    services.pluginChannels = [&pluginHost] {
        auto* host = pluginHost.load(std::memory_order_acquire);
        return host != nullptr ? host->channelNames() : std::vector<std::string>{};
    };
    services.latency = [&pluginHost](std::string_view player, std::int32_t milliseconds) {
        if (auto* host = pluginHost.load(std::memory_order_acquire))
            host->post({PlayerEventKind::kLatency, std::string{player}, {}, {}, {}, {}, 0, milliseconds});
    };
    services.clientSettings = [&pluginHost](std::string_view player, const ClientSettings& settings) {
        if (auto* host = pluginHost.load(std::memory_order_acquire))
            host->post({PlayerEventKind::kSettings, std::string{player}, {}, {}, {}, {}, 0, 0, settings});
    };
    services.resourcePackStatus = [&pluginHost](std::string_view player, wire::common::Uuid pack, std::int32_t status) {
        if (auto* host = pluginHost.load(std::memory_order_acquire))
            host->post({PlayerEventKind::kResourcePack, std::string{player}, {}, {}, pack.toString(), {}, 0, status});
    };
    services.decide = [&pluginHost](DecisionRequest request) {
        auto* host = pluginHost.load(std::memory_order_acquire);
        return host != nullptr && host->decide(std::move(request));
    };
    services.holder = holder;
    auto runtime = ProxyRuntime::create(*configuration, std::move(services));
    if (!runtime) {
        logger.error([&runtime] { return runtime.error(); });
        return 1;
    }
    runtimeRef.store(&*runtime, std::memory_order_release);

    struct RuntimeRefReset {
        std::atomic<ProxyRuntime*>& ref;

        ~RuntimeRefReset() { ref.store(nullptr, std::memory_order_release); }
    } runtimeRefReset{runtimeRef};

    signalStop.store(false);
    const auto oldInterrupt = std::signal(SIGINT, stopSignal);
    const auto oldTerminate = std::signal(SIGTERM, stopSignal);
#ifdef SIGPIPE
    std::signal(SIGPIPE, SIG_IGN);
#endif
    if (oldInterrupt == SIG_ERR || oldTerminate == SIG_ERR) {
        logger.error([] { return std::string{"Could not install shutdown signal handlers."}; });
        return 1;
    }
    std::mutex queryMutex;
    std::unique_ptr<wire::remote::QueryServer> query;
    proxy::config::QueryConfig activeQuery;
    const auto startQuery = [&](const proxy::config::QueryConfig& wanted) {
        query.reset();
        activeQuery = wanted;
        if (!wanted.enabled)
            return true;
        query = wire::remote::QueryServer::start(
            wanted.port,
            [&runtime, &configuration] {
                wire::remote::QueryServer::Info info;
                info.serverName = "Basalt Proxy";
                info.worldName = "world";
                info.version = std::string{buildInfo::kMinecraftVersion};
                info.hostIp = configuration->network.bind;
                info.serverPort = configuration->network.port;
                info.maxPlayers = static_cast<std::int32_t>(configuration->runtime.maxSessions);
                info.players = runtime->playerNames();
                return info;
            },
            logger);
        return query != nullptr;
    };
    std::mutex reloadMutex;
    const std::function<std::expected<std::string, std::string>()> reloadOutcome =
        [&]() -> std::expected<std::string, std::string> {
        const std::lock_guard reloadLock{reloadMutex};
        auto fresh = proxy::config::load(command.configDirectory);
        if (!fresh)
            return std::unexpected("Reload rejected, nothing changed: " + fresh.error());
        if (auto checked = proxy::config::loadServerList(command.configDirectory); !checked)
            return std::unexpected("Reload rejected, nothing changed: " + checked.error());
        if (auto checked = proxy::config::loadUi(command.configDirectory); !checked)
            return std::unexpected("Reload rejected, nothing changed: " + checked.error());
        auto freshGroups = proxy::config::loadGroups(command.configDirectory);
        if (!freshGroups)
            return std::unexpected("Reload rejected, nothing changed: " + freshGroups.error());
        auto freshCommands = proxy::config::loadCommands(command.configDirectory);
        if (!freshCommands)
            return std::unexpected("Reload rejected, nothing changed: " + freshCommands.error());
        auto freshMessages = proxy::config::loadMessages(command.configDirectory);
        if (!freshMessages)
            return std::unexpected("Reload rejected, nothing changed: " + freshMessages.error());
        if (auto listed = (*serverList)->reload(); !listed)
            return std::unexpected("Reload rejected, nothing changed: " + listed.error());
        if (auto drawn = (*ui)->reload(); !drawn)
            return std::unexpected("Reload rejected, nothing changed: " + drawn.error());
        const auto freshAccess = fresh->access;
        const auto freshQuery = fresh->query;
        const bool startupChanged = fresh->general.startupCommands != configuration->general.startupCommands;
        auto applied = runtime->reload(std::move(*fresh));
        if (!applied)
            return std::unexpected("Reload rejected, nothing changed: " + applied.error());
        permissions.reload(std::move(*freshGroups));
        dispatcher.configure(std::make_shared<const wire::config::CommandsConfig>(std::move(*freshCommands)));
        messages.reload(std::move(*freshMessages));
        enforceWhitelist.store(freshAccess.enforceWhitelist, std::memory_order_relaxed);
        if (freshAccess.whitelist != whitelistSetting) {
            whitelistSetting = freshAccess.whitelist;
            access.setWhitelist(freshAccess.whitelist);
        }
        std::string message = "Reloaded " + std::to_string(*applied) +
                              " server(s), limits.toml, [general] and the access options of [network]; sessions in "
                              "progress keep their snapshot.";
        {
            const std::lock_guard lock{queryMutex};
            if (freshQuery != activeQuery) {
                message += startQuery(freshQuery) ? (freshQuery.enabled ? " Query restarted." : " Query stopped.")
                                                  : " Query could not bind its port and is off.";
            }
        }
        if (startupChanged)
            message += " startup-commands only run when the proxy starts.";
        if (auto* host = pluginHost.load(std::memory_order_acquire))
            message += " Reloaded " + std::to_string(host->reload()) + " plugin(s).";
        return message;
    };
    const std::function<std::string()> reloadConfiguration = [&]() -> std::string {
        auto outcome = reloadOutcome();
        return outcome ? std::move(*outcome) : std::move(outcome.error());
    };
    detail::CommandEnvironment environment;
    environment.players = players->get();
    environment.permissions = &permissions;
    environment.access = &access;
    environment.roster = &roster;
    environment.messages = &messages;
    environment.dispatcher = &dispatcher;
    environment.onlineMode = configuration->network.onlineMode;
    environment.servers = backendNames;
    environment.serverStates = [&runtime] {
        std::vector<detail::ServerState> states;
        for (const auto& server : runtime->backends())
            states.push_back({server.name, server.healthy});
        return states;
    };
    environment.serverGroups = [&runtime] {
        std::vector<detail::ServerGroupState> groups;
        for (const auto& group : runtime->serverGroups()) {
            detail::ServerGroupState state{group.name, {}};
            for (const auto& member : group.servers)
                state.servers.push_back({member.name, member.healthy});
            groups.push_back(std::move(state));
        }
        return groups;
    };
    environment.send = [&runtime, &bedrockPlayers](std::string_view player, std::string_view backend) {
        auto* bedrockSide = bedrockPlayers.load(std::memory_order_acquire);
        if (bedrockSide != nullptr && bedrockSide->connect(player, backend))
            return detail::SendResult::kAccepted;
        auto request = runtime->sendPlayer(player, backend);
        if (!request)
            return request.error() == BackendChangeError::kBusy ? detail::SendResult::kBusy
                                                                : detail::SendResult::kNotFound;
        for (int waited = 0; waited < 200; ++waited) {
            if (const auto result = request->result()) {
                switch (*result) {
                case BackendChangeResult::kAccepted:
                    return detail::SendResult::kAccepted;
                case BackendChangeResult::kPlayerNotFound:
                    return detail::SendResult::kNotFound;
                case BackendChangeResult::kUnavailable:
                    return detail::SendResult::kUnavailable;
                case BackendChangeResult::kStopped:
                    return detail::SendResult::kStopped;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{25});
        }
        return detail::SendResult::kBusy;
    };
    environment.kick = kickPlayer;
    environment.reload = reloadOutcome;
    environment.status = [&runtime, &bedrockPlayers] {
        auto* side = bedrockPlayers.load(std::memory_order_acquire);
        return detail::statusText(*runtime, side != nullptr ? std::optional{side->playingCount()} : std::nullopt);
    };
    environment.antibot = [&runtime](std::span<const std::string_view> words) {
        return runtime->antibotCommand(words);
    };
    environment.stop = [&stopping] { stopping.request_stop(); };
    environment.restart = [&stopping, &restart, holder] {
        // A holder starts the next process itself; without one this process runs itself again once it has wound down.
        if (holder)
            holder->restarting();
        else
            restart = true;
        stopping.request_stop();
    };
    environment.plugins = [&pluginHost] {
        auto* host = pluginHost.load(std::memory_order_acquire);
        return host != nullptr ? host->names() : std::vector<std::string>{};
    };
    environment.market = market.get();
    environment.tellConsole = consoleSource.reply;
    environment.enforceWhitelist = [&enforceWhitelist] { return enforceWhitelist.load(std::memory_order_relaxed); };
    detail::registerBuiltinCommands(environment);
    detail::warnRetiredPluginFiles(command.configDirectory, logger);
    std::unique_ptr<proxy::plugins::PluginHost> plugins;
    if (configuration->plugins.enabled) {
        auto setup = detail::makePluginSetup(configuration, runtime, bedrockPlayers, tellPlayer, kickPlayer,
                                             commandService, consoleSource, dispatcher, permissions, packetRegistry);
        auto started = proxy::plugins::PluginHost::start(std::move(setup.settings), std::move(setup.hooks));
        if (!started) {
            logger.error([&started] { return started.error(); });
            return 1;
        }
        plugins = std::move(*started);
        pluginHost.store(plugins.get(), std::memory_order_release);
        logger.info([&plugins] { return "Loaded " + std::to_string(plugins->loaded()) + " plugin(s)."; });
    } else if (std::ranges::any_of(configuration->backends, [](const auto& b) { return b.bungeeMessages; })) {
        logger.warn([] {
            return std::string{"bungee-messages is on but plugins are disabled: only GetServer, GetServers, UUID and "
                               "Connect are answered. Set enabled = true under [plugins] in proxy.toml for the rest."};
        });
    }
#if !defined(_WIN32)
    const auto oldReload = std::signal(SIGHUP, reloadSignal);
#endif
    const auto fingerprint = [&command, &configuration] {
        std::map<std::string, std::pair<std::filesystem::file_time_type, std::uintmax_t>> seen;
        std::error_code error;
        const auto add = [&seen, &error](const std::filesystem::path& root, bool recursive) {
            if (!std::filesystem::is_directory(root, error))
                return;
            const auto record = [&seen, &error](const std::filesystem::directory_entry& entry) {
                if (entry.is_regular_file(error))
                    seen[entry.path().string()] = {entry.last_write_time(error), entry.file_size(error)};
            };
            if (recursive)
                for (const auto& entry : std::filesystem::recursive_directory_iterator{root, error})
                    record(entry);
            else
                for (const auto& entry : std::filesystem::directory_iterator{root, error})
                    record(entry);
        };
        add(command.configDirectory, false);
        if (configuration->plugins.enabled)
            add(proxy::config::PluginsConfig::kDirectory, true);
        return seen;
    };
    std::jthread signals{[&](std::stop_token stop) {
        auto watched = fingerprint();
        auto pending = watched;
        bool changing = false;
        auto nextLook = std::chrono::steady_clock::now();
        while (!stop.stop_requested() && !signalStop.load(std::memory_order_relaxed)) {
            if (signalReload.exchange(false, std::memory_order_relaxed)) {
                logger.info([&] { return reloadConfiguration(); });
                watched = pending = fingerprint();
                changing = false;
            }
            if (configuration->reload.watchFiles && std::chrono::steady_clock::now() >= nextLook) {
                nextLook =
                    std::chrono::steady_clock::now() + std::chrono::milliseconds{configuration->reload.intervalMs};
                auto current = fingerprint();
                if (changing && current == pending) {
                    logger.info([&] { return "Files changed. " + reloadConfiguration(); });
                    watched = pending = current;
                    changing = false;
                } else if (current != watched) {
                    changing = true;
                    pending = std::move(current);
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{50});
        }
        if (signalStop.load(std::memory_order_relaxed))
            stopping.request_stop();
    }};
    logger.info([&runtime] {
        return "Listening on port " + std::to_string(runtime->port()) + " with " + std::to_string(runtime->ioLoops()) +
               " I/O loops.";
    });
    logger.warn([] {
        return std::string{"Proxy is under development; only verified protocol and server combinations are supported."};
    });
    std::unique_ptr<detail::BedrockStatus> bedrock;
    if (configuration->bedrock.enabled) {
        std::shared_ptr<const detail::NativeForwarding> nativeForwarding;
        if (std::ranges::any_of(configuration->backends, [](const proxy::config::BackendConfig& backend) {
                return backend.forwarding == wire::auth::forwarding::ForwardingMode::Basalt;
            })) {
            auto signing = detail::loadOrCreateForwardingKey(configuration->forwarding.keyFile);
            if (!signing) {
                logger.error([&signing] { return signing.error(); });
                return 1;
            }
            nativeForwarding = std::make_shared<const detail::NativeForwarding>(detail::NativeForwarding{
                std::move(*signing), configuration->forwarding.proxyId, configuration->network.onlineMode,
                detail::delegatesTranslation(configuration->translation), configuration->bedrock.delegate});
        }
        auto language = detail::loadBedrockLanguage(configuration->bedrock.language);
        if (!language) {
            logger.error([&language] { return language.error(); });
            return 1;
        }
        bedrock = std::make_unique<detail::BedrockStatus>(
            configuration->bedrock, [&serverList] { return (*serverList)->bedrockMotd(); },
            [&runtime] { return runtime->sessionCount(); }, configuration->runtime.maxSessions,
            [&runtime]() { return runtime->defaultBackend(); },
            [&pluginHost, &roster](PlayerEvent event) {
                roster.apply(event);
                if (auto* host = pluginHost.load(std::memory_order_acquire))
                    host->post(std::move(event));
            },
            *language, [&runtime](std::string_view name) { return runtime->backendConfig(name); }, nativeForwarding,
            configuration->network.onlineMode, configuration->admission,
            detail::BedrockSession::Commands{playerCommand, playerCommandSpecs,
                                             [&bedrockPlayers](std::string_view player, std::string_view backend) {
                                                 auto* side = bedrockPlayers.load(std::memory_order_acquire);
                                                 return side != nullptr && side->connect(player, backend);
                                             },
                                             [&runtime] { return runtime->backendNames(); }, loginGate});
        bedrock->guard(
            {[&runtime](std::string_view address, bool connecting) {
                 return runtime->bedrockOffline(address, connecting);
             },
             [&runtime](std::string_view address, std::string_view name, std::string_view xuid, bool authenticated) {
                 return runtime->bedrockLogin(address, name, xuid, authenticated);
             },
             [&runtime](std::string_view address) { runtime->bedrockFailed(address); },
             [&runtime] { return runtime->bedrockPacketsPerSecond(); },
             [&runtime] { return runtime->bedrockLoginSeconds(); }});
        if (!bedrock->start()) {
            logger.error([&configuration] {
                return "Could not start Bedrock on port " + std::to_string(configuration->bedrock.port) +
                       "; see the messages above.";
            });
            return 1;
        }
        bedrockPlayers.store(bedrock.get(), std::memory_order_release);
        logger.info([&bedrock] {
            std::string line = "Bedrock over";
            if (bedrock->rakNetOn())
                line += " RakNet on UDP port " + std::to_string(bedrock->port());
            if (bedrock->netherNetOn())
                line += std::string{bedrock->rakNetOn() ? " and" : ""} + " NetherNet on TCP port " +
                        std::to_string(bedrock->port()) + " and UDP port " +
                        std::to_string(bedrock->netherNetIcePort());
            return line + ".";
        });
    }
    {
        const std::lock_guard lock{queryMutex};
        if (!startQuery(configuration->query)) {
            logger.error([] { return std::string{"Could not bind the query port."}; });
            return 1;
        }
    }
    std::unique_ptr<proxy::remote::RemoteApi> remoteApi;
    if (remoteConfiguration->api.enabled) {
        proxy::remote::RemoteHooks hooks;
        hooks.runtime = &*runtime;
        hooks.command = [&dispatcher](std::string_view line) {
            proxy::remote::CommandReply reply;
            CommandSource source{"API", true, [&reply](std::string_view miniMessage) {
                                     reply.lines.push_back(detail::Messages::plain(miniMessage));
                                 }};
            const CommandResult result = dispatcher.execute(source, line);
            reply.outcome = result.outcome;
            return reply;
        };
        hooks.playerOnline = [&roster](std::string_view player) { return roster.find(player).has_value(); };
        if (configuration->bedrock.enabled) {
            hooks.bedrockPlaying = [&bedrockPlayers]() -> std::size_t {
                auto* side = bedrockPlayers.load(std::memory_order_acquire);
                return side != nullptr ? side->playingCount() : 0;
            };
        }
        hooks.loadedPlugins = [&plugins]() -> std::size_t { return plugins ? plugins->loaded() : 0; };
        auto started = proxy::remote::RemoteApi::start(*remoteConfiguration, std::move(hooks),
                                                       std::string{wire::remote::kDefaultApiTokenPath});
        if (!started) {
            logger.error([&started] { return started.error(); });
            return 1;
        }
        remoteApi = std::move(*started);
        logger.info([&] {
            return "Remote API on " + remoteConfiguration->api.bind + ":" + std::to_string(remoteApi->port()) + ".";
        });
        if (remoteConfiguration->api.bind != "127.0.0.1" && remoteConfiguration->api.bind != "::1")
            logger.warn([] {
                return std::string{
                    "The remote API speaks plain HTTP on a non-loopback address; put TLS in front of it."};
            });
    }
    std::jthread updateChecker;
    if (configuration->runtime.updateChecker &&
        wire::remote::updateChecker::parseVersion(buildInfo::kVersion).has_value()) {
        updateChecker = std::jthread{[&logger](std::stop_token stop) {
            wire::remote::updateChecker::checkAndAnnounce(kUpdateProduct, buildInfo::kVersion, logger, stop);
        }};
    }
    std::jthread console{[&](std::stop_token stop) {
        for (const auto& line : configuration->general.startupCommands) {
            consoleLogger.info([&] { return "Startup command '" + line + "'"; });
            commandService.run(consoleSource, line);
            if (stopping.stop_requested())
                return;
        }
        detail::runConsole(commandService, dispatcher, stop);
    }};
    (*serverList)->setLoading(false);
    const auto result = runtime->run(stopping.get_token());
    runtimeRef.store(nullptr, std::memory_order_release);
    remoteApi.reset();
    if (updateChecker.joinable()) {
        updateChecker.request_stop();
        updateChecker.join();
    }
    console.request_stop();
    console.join();
    bedrockPlayers.store(nullptr, std::memory_order_release);
    bedrock.reset();
    if (market)
        market->close();
    pluginHost.store(nullptr, std::memory_order_release);
    plugins.reset();
    signals.request_stop();
    signals.join();
    std::signal(SIGINT, oldInterrupt);
    std::signal(SIGTERM, oldTerminate);
#if !defined(_WIN32)
    std::signal(SIGHUP, oldReload);
#endif
    if (!result) {
        logger.error([&result] { return result.error(); });
        return 1;
    }
    logger.info([] { return std::string{"Proxy stopped."}; });
#if defined(BASALT_HAS_JAVA)
    if (wire::java::JavaMachine::leftRunning()) {
        std::fflush(nullptr);
        std::_Exit(0);
    }
#endif
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    wire::common::panic::install("Basalt Proxy", std::string{buildInfo::kVersion}, std::string{kIssuesUrl});

    const std::vector<std::string_view> args{argv + 1, argv + argc};
    const CliCommand command = cli::parse(args);
    if (std::holds_alternative<cliCommand::ShowHelp>(command)) {
        std::puts(cli::helpText().c_str());
        return 0;
    }
    if (std::holds_alternative<cliCommand::ShowVersion>(command)) {
        std::puts(cli::versionLine().c_str());
        return 0;
    }
    if (const auto* invalid = std::get_if<cliCommand::Invalid>(&command); invalid != nullptr) {
        std::puts(invalid->message.c_str());
        return kUsageExitCode;
    }
    std::atomic<bool> restart{false};
    const int status = run(std::get<cliCommand::Run>(command), {argv, argv + argc}, restart);
    return status == 0 && restart.load() ? runAgain(argv) : status;
}
