#include "BuiltinCommands.hpp"

#include <utility>

namespace basalt::proxy::runtime::detail {
namespace {
using wire::market::Line;
using wire::market::Tone;

std::string markup(const Line& line) {
    const std::string_view color = line.tone == Tone::Good ? "green" : line.tone == Tone::Bad ? "red" : "gray";
    std::string text = "<" + std::string{color} + ">" + Messages::escape(line.text) + "</" + std::string{color} + ">";
    if (!line.url.empty())
        text += " <aqua>" + Messages::escape(line.url) + "</aqua>";
    return text;
}

/// A console reply may belong to a remote request that is over by the time the marketplace answers.
wire::market::Say sayTo(const CommandEnvironment& env, const CommandContext& context) {
    auto reply = context.source().console ? env.tellConsole : context.source().reply;
    return [reply = std::move(reply)](const Line& line) {
        if (reply)
            reply(markup(line));
    };
}
} // namespace

void addMarketCommands(CommandNode& plugins, const CommandEnvironment& env) {
    using Node = CommandNode;
    using Kind = ArgumentKind;
    const auto search = [env](const CommandContext& context) {
        env.market->search(std::string{context.has("query") ? context.text("query") : std::string_view{}},
                           sayTo(env, context));
    };
    const auto install = [env](const CommandContext& context) {
        env.market->install(std::string{context.text("plugin")},
                            std::string{context.has("version") ? context.text("version") : std::string_view{}},
                            sayTo(env, context));
    };
    const auto update = [env](const CommandContext& context) {
        env.market->update(std::string{context.has("plugin") ? context.text("plugin") : std::string_view{}},
                           sayTo(env, context));
    };
    plugins.then(Node::literal("search").executes(search).then(Node::argument("query", Kind::kText).executes(search)));
    plugins.then(Node::literal("install").then(Node::argument("plugin", Kind::kWord)
                                                   .executes(install)
                                                   .then(Node::argument("version", Kind::kWord).executes(install))));
    plugins.then(Node::literal("update").executes(update).then(Node::argument("plugin", Kind::kWord).executes(update)));
    plugins.then(Node::literal("login").executes(
        [env](const CommandContext& context) { env.market->login(sayTo(env, context)); }));
    plugins.then(Node::literal("logout").executes(
        [env](const CommandContext& context) { env.market->logout(sayTo(env, context)); }));
}

} // namespace basalt::proxy::runtime::detail
