#include "BuiltinCommands.hpp"

#include <basalt/wire/auth/LoginAuthentication.hpp>
#include <basalt/wire/common/Uuid.hpp>
#include <basalt/wire/common/placeholder/Placeholders.hpp>

#include <algorithm>
#include <map>

namespace basalt::proxy::runtime::detail {
namespace {

using Node = CommandNode;
using Kind = ArgumentKind;

constexpr std::string_view kOwner = "basalt";

} // namespace

void ensureKnown(const CommandEnvironment& environment, const PlayerIdentity& player) {
    const bool known = environment.players->locked([&](auto& players, auto&) { return players.exists(player.uuid); });
    if (!known)
        environment.players->recordLogin(player.uuid, player.name, std::nullopt);
}

namespace {

void add(const CommandEnvironment& environment, std::string name, std::string description, Node root,
         std::vector<std::string> aliases = {}) {
    const std::string permission = "basalt.command." + name;
    CommandRegistration registration;
    registration.root = std::move(root);
    aliases.push_back("basalt:" + name);
    registration.aliases = std::move(aliases);
    registration.permission = permission;
    registration.description = std::move(description);
    registration.owner = std::string{kOwner};
    static_cast<void>(environment.dispatcher->add(std::move(registration)));
}

} // namespace

std::string_view sendMessageKey(SendResult result, std::string_view accepted) {
    switch (result) {
    case SendResult::kAccepted:
        return accepted;
    case SendResult::kNotFound:
        return "send-not-found";
    case SendResult::kUnavailable:
        return "send-unavailable";
    case SendResult::kBusy:
        return "send-busy";
    case SendResult::kStopped:
        return "send-stopped";
    }
    return "send-unavailable";
}

std::string_view statusKey(bool healthy) { return healthy ? "status-up" : "status-down"; }

bool hasServer(const CommandEnvironment& environment, std::string_view name) {
    const auto names = environment.servers();
    return std::ranges::find(names, name) != names.end();
}

std::vector<std::string> groupNames(const CommandEnvironment& environment) {
    std::vector<std::string> names;
    for (const ServerGroupState& group : environment.serverGroups())
        names.push_back(group.name);
    return names;
}

std::string joined(const std::vector<std::string>& names) {
    std::string text;
    for (const std::string& name : names)
        text += (text.empty() ? "" : ", ") + name;
    return text.empty() ? "-" : text;
}

std::optional<PlayerIdentity> resolvePlayer(const CommandEnvironment& environment, std::string_view name) {
    if (const auto online = environment.roster->find(name))
        return PlayerIdentity{online->name, online->uuid};
    auto stored = environment.players->locked([&](auto& players, auto&) -> std::optional<PlayerIdentity> {
        const auto uuid = players.findUuidByName(name);
        return uuid ? std::optional{PlayerIdentity{std::string{name}, *uuid}} : std::nullopt;
    });
    if (stored)
        return stored;
    if (!environment.onlineMode && wire::auth::validLoginName(name))
        return PlayerIdentity{std::string{name}, wire::common::Uuid::offlinePlayer(name).toString()};
    return std::nullopt;
}

void registerBuiltinCommands(const CommandEnvironment& environment) {
    const CommandEnvironment env = environment;
    const auto say = [env](const CommandContext& context, std::string_view key, const MessageArgs& args = {}) {
        context.reply(env.messages->command(key, args));
    };

    add(env, "help", "Lists the commands you can use.",
        Node::literal("help").executes([env](const CommandContext& context) {
            context.reply(env.messages->command("help-header"));
            for (const HelpEntry& entry : env.dispatcher->help(context.source()))
                context.reply(
                    env.messages->command("help-entry", {{"usage", entry.usage}, {"description", entry.description}}));
        }),
        {"?"});

    add(env, "list", "Shows how many players are online.",
        Node::literal("list").executes([env](const CommandContext& context) {
            std::vector<std::string> names;
            for (const auto& entry : env.roster->all())
                names.push_back(entry.name);
            context.reply(
                env.messages->command("list", {{"online", std::to_string(names.size())}, {"players", joined(names)}}));
        }));

    add(env, "glist", "Shows the players on every server.",
        Node::literal("glist").executes([env](const CommandContext& context) {
            std::map<std::string, std::vector<std::string>> byServer;
            std::map<std::string, bool> healthy;
            for (const ServerState& server : env.serverStates()) {
                byServer[server.name];
                healthy[server.name] = server.healthy;
            }
            const auto entries = env.roster->all();
            for (const auto& entry : entries)
                byServer[entry.backend].push_back(entry.name);
            for (const auto& [server, names] : byServer)
                context.reply(env.messages->command(
                    healthy[server] ? "glist-server" : "glist-server-down",
                    {{"server", server}, {"count", std::to_string(names.size())}, {"players", joined(names)}}));
            for (const ServerGroupState& group : env.serverGroups()) {
                std::vector<std::string> members;
                for (const ServerState& member : group.servers)
                    members.push_back(member.name + " (" +
                                      Messages::plain(env.messages->command(statusKey(member.healthy))) + ")");
                context.reply(
                    env.messages->command("glist-group", {{"group", group.name}, {"servers", joined(members)}}));
            }
            context.reply(env.messages->command("glist-total", {{"total", std::to_string(entries.size())}}));
        }));

    Node server = Node::literal("server");
    server.executes([env](const CommandContext& context) {
        const auto current = env.roster->find(context.source().name);
        context.reply(
            env.messages->command("server-current", {{"server", current ? current->backend : std::string{"-"}},
                                                     {"servers", joined(env.servers())},
                                                     {"groups", joined(groupNames(env))}}));
    });
    server.then(Node::argument("server", Kind::kServer).executes([env](const CommandContext& context) {
        const std::string target{context.text("server")};
        if (context.source().console) {
            context.reply(env.messages->command("server-players-only"));
        } else if (!hasServer(env, target)) {
            context.reply(env.messages->command("unknown-server", {{"server", target}}));
        } else {
            context.reply(
                env.messages->command(sendMessageKey(env.send(context.source().name, target), "server-sending"),
                                      {{"server", target}, {"player", context.source().name}}));
        }
    }));
    add(env, "server", "Moves you to another server.", std::move(server));

    add(env, "send", "Sends a player, or everyone, to a server.",
        Node::literal("send").then(
            Node::argument("player", Kind::kPlayer)
                .then(Node::argument("server", Kind::kServer).executes([env](const CommandContext& context) {
                    const std::string target{context.text("server")};
                    const std::string who{context.text("player")};
                    if (!hasServer(env, target)) {
                        context.reply(env.messages->command("unknown-server", {{"server", target}}));
                        return;
                    }
                    std::vector<std::string> names;
                    if (who == "all") {
                        for (const auto& entry : env.roster->all())
                            names.push_back(entry.name);
                    } else if (const auto online = env.roster->find(who)) {
                        names.push_back(online->name);
                    } else {
                        context.reply(env.messages->command("not-online", {{"player", who}}));
                        return;
                    }
                    for (const std::string& name : names) {
                        context.reply(env.messages->command(sendMessageKey(env.send(name, target), "send-ok"),
                                                            {{"player", name}, {"server", target}}));
                    }
                }))));

    add(env, "status", "Shows the proxy's counters.",
        Node::literal("status").executes([env](const CommandContext& context) {
            context.reply(Messages::escape(env.status ? env.status() : std::string{"No status available."}));
        }));

    const auto antibotRun = [env](const CommandContext& context, std::vector<std::string_view> words) {
        context.reply(Messages::escape(env.antibot ? env.antibot(words) : std::string{"Antibot is not available."}));
    };
    add(env, "antibot", "Shows or controls the antibot (status, list, attack, ban, unban, verify, unverify, verified).",
        Node::literal("antibot")
            .executes([antibotRun](const CommandContext& context) { antibotRun(context, {}); })
            .then(Node::argument("action", Kind::kWord)
                      .executes([antibotRun](const CommandContext& context) {
                          antibotRun(context, {context.text("action")});
                      })
                      .then(Node::argument("target", Kind::kWord).executes([antibotRun](const CommandContext& context) {
                          antibotRun(context, {context.text("action"), context.text("target")});
                      }))));

    add(env, "stop", "Stops the proxy.", Node::literal("stop").executes([env, say](const CommandContext& context) {
        say(context, "stopping");
        env.stop();
    }));

    add(env, "restart", "Restarts the proxy.",
        Node::literal("restart").executes([env, say](const CommandContext& context) {
            say(context, "restarting");
            env.restart();
        }));

    add(env, "reload", "Reloads the configuration and the plugins.",
        Node::literal("reload").executes([env](const CommandContext& context) {
            const auto result =
                env.reload
                    ? env.reload()
                    : std::expected<std::string, std::string>{std::unexpected(std::string{"Reload is not available."})};
            context.reply(Messages::escape(result ? *result : result.error()));
            if (!result)
                context.fail();
        }));

    Node plugins = Node::literal("plugins");
    plugins.executes([env](const CommandContext& context) {
        const auto names = env.plugins ? env.plugins() : std::vector<std::string>{};
        context.reply(
            env.messages->command("plugins", {{"count", std::to_string(names.size())}, {"plugins", joined(names)}}));
    });
    if (env.market != nullptr)
        addMarketCommands(plugins, env);
    add(env, "plugins", "Lists the loaded plugins, and finds, installs and updates published ones.", std::move(plugins),
        {"pl"});

    const auto setOperator = [env](bool on) {
        return [env, on](const CommandContext& context) {
            const std::string name{context.text("player")};
            const auto player = resolvePlayer(env, name);
            if (!player) {
                context.reply(env.messages->command("unknown-player", {{"player", name}}));
                return;
            }
            ensureKnown(env, *player);
            static_cast<void>(env.permissions->setGroup(
                player->name, on ? std::optional{env.permissions->operatorGroup()} : std::nullopt));
            context.reply(env.messages->command(on ? "op-ok" : "deop-ok", {{"player", player->name}}));
        };
    };
    add(env, "op", "Makes a player an operator.",
        Node::literal("op").then(Node::argument("player", Kind::kPlayer).executes(setOperator(true))));
    add(env, "deop", "Takes operator away from a player.",
        Node::literal("deop").then(Node::argument("player", Kind::kPlayer).executes(setOperator(false))));

    Node group = Node::literal("group");
    group.then(Node::literal("list").executes([env](const CommandContext& context) {
        context.reply(env.messages->command("group-list", {{"groups", joined(env.permissions->groupNames())}}));
    }));
    group.then(Node::literal("get").then(
        Node::argument("player", Kind::kPlayer).executes([env](const CommandContext& context) {
            const std::string name{context.text("player")};
            context.reply(
                env.messages->command("group-info", {{"player", name}, {"group", env.permissions->groupOf(name)}}));
        })));
    group.then(Node::literal("members").then(
        Node::argument("group", Kind::kGroup).executes([env](const CommandContext& context) {
            const std::string name{context.text("group")};
            if (!env.permissions->groupExists(name)) {
                context.reply(env.messages->command(
                    "group-unknown", {{"group", name}, {"groups", joined(env.permissions->groupNames())}}));
                return;
            }
            const auto members = env.permissions->membersOf(name);
            context.reply(env.messages->command(
                "group-members",
                {{"group", name}, {"count", std::to_string(members.size())}, {"players", joined(members)}}));
        })));
    group.then(Node::literal("set").then(
        Node::argument("player", Kind::kPlayer)
            .then(Node::argument("group", Kind::kGroup).executes([env](const CommandContext& context) {
                const std::string name{context.text("player")};
                const std::string target{context.text("group")};
                if (!env.permissions->groupExists(target)) {
                    context.reply(env.messages->command(
                        "group-unknown", {{"group", target}, {"groups", joined(env.permissions->groupNames())}}));
                    return;
                }
                const auto player = resolvePlayer(env, name);
                if (!player) {
                    context.reply(env.messages->command("unknown-player", {{"player", name}}));
                    return;
                }
                ensureKnown(env, *player);
                const std::string lowered = wire::common::placeholder::lowercaseAscii(target);
                const bool toDefault = lowered == env.permissions->defaultGroup();
                static_cast<void>(
                    env.permissions->setGroup(player->name, toDefault ? std::nullopt : std::optional{lowered}));
                context.reply(env.messages->command("group-set", {{"player", player->name}, {"group", lowered}}));
            }))));
    add(env, "group", "Manages permission groups and who is in them.", std::move(group));

    registerAccessCommands(env);
}

} // namespace basalt::proxy::runtime::detail
