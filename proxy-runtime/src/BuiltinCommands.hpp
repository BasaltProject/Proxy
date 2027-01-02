#pragma once

#include "AccessControl.hpp"
#include "Messages.hpp"
#include "OnlineRoster.hpp"
#include "PermissionService.hpp"
#include "PlayerDirectory.hpp"

#include <basalt/proxy/runtime/CommandDispatcher.hpp>
#include <basalt/wire/market/MarketDesk.hpp>

#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace basalt::proxy::runtime::detail {

enum class SendResult { kAccepted, kNotFound, kUnavailable, kBusy, kStopped };

struct ServerState {
    std::string name;
    bool healthy = true;
};

struct ServerGroupState {
    std::string name;
    std::vector<ServerState> servers;
};

/// What the proxy's own commands act on.
struct CommandEnvironment {
    PlayerDirectory* players = nullptr;
    PermissionService* permissions = nullptr;
    AccessControl* access = nullptr;
    OnlineRoster* roster = nullptr;
    const Messages* messages = nullptr;
    CommandDispatcher* dispatcher = nullptr;
    bool onlineMode = true;
    std::function<std::vector<std::string>()> servers;
    /// Every server with whether the health check has it up; all up when the check is off.
    std::function<std::vector<ServerState>()> serverStates;
    std::function<std::vector<ServerGroupState>()> serverGroups;
    /// Waits, briefly, for the proxy to say whether the move was accepted.
    std::function<SendResult(std::string_view player, std::string_view server)> send;
    std::function<void(std::string_view player, std::string_view miniMessage)> kick;
    std::function<std::expected<std::string, std::string>()> reload;
    std::function<std::string()> status;
    std::function<std::string(std::span<const std::string_view> words)> antibot;
    std::function<void()> stop;
    std::function<void()> restart;
    std::function<std::vector<std::string>()> plugins;
    /// Null when the marketplace or the plugins are off.
    wire::market::MarketDesk* market = nullptr;
    /// Prints to the console, for answers that arrive after a console command has returned.
    std::function<void(std::string_view miniMessage)> tellConsole;
    std::function<bool()> enforceWhitelist;
};

struct PlayerIdentity {
    std::string name;
    std::string uuid;
};

/// A player the command can name: seen before, online now, or derivable offline.
[[nodiscard]] std::optional<PlayerIdentity> resolvePlayer(const CommandEnvironment& environment, std::string_view name);

void ensureKnown(const CommandEnvironment& environment, const PlayerIdentity& player);

[[nodiscard]] std::string_view sendMessageKey(SendResult result, std::string_view accepted);

[[nodiscard]] bool hasServer(const CommandEnvironment& environment, std::string_view name);

[[nodiscard]] std::string joined(const std::vector<std::string>& names);

void registerBuiltinCommands(const CommandEnvironment& environment);
void registerAccessCommands(const CommandEnvironment& environment);
/// Adds search, install, update, login and logout to `/plugins`.
void addMarketCommands(CommandNode& plugins, const CommandEnvironment& environment);

} // namespace basalt::proxy::runtime::detail
