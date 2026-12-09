#include "BackendLogin.hpp"
#include "ClientSession.hpp"

#include <basalt/proxy/runtime/ProxyRuntime.hpp>
#include <basalt/wire/chat/ChatMessage.hpp>
#include <basalt/wire/common/json/Json.hpp>
#include <basalt/wire/common/placeholder/Placeholders.hpp>
#include <basalt/wire/multiversion/ProtocolVersions.hpp>
#include <basalt/wire/multiversion/java/OlderCommands.hpp>
#include <basalt/wire/protocol/ProtocolBuffer.hpp>
#include <basalt/wire/protocol/VarInt.hpp>
#include <basalt/wire/protocol/login/LoginPackets.hpp>
#include <basalt/wire/protocol/play/ChatPackets.hpp>
#include <basalt/wire/protocol/play/CommandPackets.hpp>
#include <basalt/wire/protocol/play/HudPackets.hpp>
#include <basalt/wire/protocol/play/PlayPackets.hpp>
#include <basalt/wire/text/ComponentJson.hpp>
#include <basalt/wire/text/MiniMessage.hpp>

#include <algorithm>
#include <cctype>
#include <map>

namespace basalt::proxy::runtime::detail {
namespace {

namespace play = wire::protocol::play;

constexpr std::size_t kMaxAddedNodes = 512;

[[nodiscard]] play::ArgumentParser parserOf(const PlayerCommandSpec::Argument& argument) {
    using Kind = PlayerCommandSpec::Kind;
    switch (argument.kind) {
    case Kind::kText:
        return play::ArgumentParser{play::argumentType::kGreedyString};
    case Kind::kInt: {
        play::ArgumentParser::Bounds<std::int32_t> bounds;
        if (argument.min)
            bounds.min = static_cast<std::int32_t>(std::clamp<std::int64_t>(*argument.min, INT32_MIN, INT32_MAX));
        if (argument.max)
            bounds.max = static_cast<std::int32_t>(std::clamp<std::int64_t>(*argument.max, INT32_MIN, INT32_MAX));
        return play::ArgumentParser{play::argumentType::kInteger, bounds};
    }
    case Kind::kFloat:
        return play::ArgumentParser{play::argumentType::kDouble, play::ArgumentParser::Bounds<double>{}};
    case Kind::kBool:
        return play::ArgumentParser{play::argumentType::kBool};
    case Kind::kWord:
        break;
    }
    return play::ArgumentParser{play::argumentType::kWord};
}

} // namespace

bool ClientSession::relayCommandTree(std::span<const std::uint8_t> original) {
    auto specs =
        playerCommandSpecs_ && profile_ ? playerCommandSpecs_(profile_->name) : std::vector<PlayerCommandSpec>{};
    if (specs.empty())
        return queuePacket(original);
    wire::io::ByteBuffer view;
    view.writeBytes(frame_.readable());
    namespace java = wire::multiversion::java;
    // A raw backend is older than 26.4, whose argument types and suggestions are numbered differently.
    std::optional<play::CommandsPacket> tree;
    if (!rawNow())
        tree = play::CommandsPacket::read(view);
    else if (const auto older = java::commands777::CommandsPacket::read(view))
        tree = java::olderCommands::from26_3(*older);
    if (!tree || view.readableBytes() != 0 || tree->rootIndex < 0 ||
        static_cast<std::size_t>(tree->rootIndex) >= tree->nodes.size())
        return queuePacket(original);
    const auto rootIndex = static_cast<std::size_t>(tree->rootIndex);
    // The commands the backend already has keep their own nodes; ours are added for the rest.
    std::vector<std::string> taken;
    for (const std::int32_t child : tree->nodes[rootIndex].children)
        if (child >= 0 && static_cast<std::size_t>(child) < tree->nodes.size())
            taken.push_back(tree->nodes[static_cast<std::size_t>(child)].name.value_or(std::string{}));
    backendCommands_.clear();
    for (const std::string& name : taken)
        backendCommands_.push_back(wire::common::placeholder::lowercaseAscii(name));
    const std::size_t original_count = tree->nodes.size();
    std::map<std::string, std::int32_t> literals;
    const auto child = [&](std::int32_t parent, const std::string& name) -> std::int32_t {
        const std::string key = std::to_string(parent) + "/" + name;
        if (const auto found = literals.find(key); found != literals.end())
            return found->second;
        const auto index = static_cast<std::int32_t>(tree->nodes.size());
        play::CommandNodeData node;
        node.kind = play::CommandNodeData::Kind::Literal;
        node.name = name;
        tree->nodes.push_back(std::move(node));
        tree->nodes[static_cast<std::size_t>(parent)].children.push_back(index);
        literals.emplace(key, index);
        return index;
    };
    for (const PlayerCommandSpec& spec : specs) {
        if (spec.literals.empty() ||
            tree->nodes.size() - original_count + spec.arguments.size() + spec.literals.size() > kMaxAddedNodes)
            continue;
        if (std::ranges::find(taken, spec.literals.front()) != taken.end())
            continue;
        std::int32_t at = tree->rootIndex;
        for (const std::string& literal : spec.literals)
            at = child(at, literal);
        // A node ends the command when everything after it is optional.
        std::size_t firstOptional = spec.arguments.size();
        while (firstOptional > 0 && spec.arguments[firstOptional - 1].optional)
            --firstOptional;
        tree->nodes[static_cast<std::size_t>(at)].executable = firstOptional == 0;
        for (std::size_t i = 0; i < spec.arguments.size(); ++i) {
            const auto& argument = spec.arguments[i];
            const auto index = static_cast<std::int32_t>(tree->nodes.size());
            play::CommandNodeData node;
            node.kind = play::CommandNodeData::Kind::Argument;
            node.name = argument.name;
            node.parser = parserOf(argument);
            if (argument.suggest)
                node.suggestion = play::CommandSuggestionProvider{};
            node.executable = i + 1 >= firstOptional;
            tree->nodes.push_back(std::move(node));
            tree->nodes[static_cast<std::size_t>(at)].children.push_back(index);
            at = index;
        }
        if (spec.arguments.empty())
            tree->nodes[static_cast<std::size_t>(at)].executable = true;
    }
    wire::io::ByteBuffer out;
    wire::protocol::varInt::write(out, play::CommandsPacket::kId);
    if (rawNow())
        java::olderCommands::from26_4(*tree).write(out);
    else
        tree->write(out);
    return queuePacket(out.readable());
}

bool ClientSession::answerSuggestions(const play::CommandSuggestionRequestPacket& request) {
    const auto options = commandSuggestions_(profile_->name, request.command);
    if (!options)
        return false;
    const auto word = request.command.rfind(' ');
    const auto start = static_cast<std::int32_t>(word == std::string::npos ? 0 : word + 1);
    play::CommandSuggestionsPacket answer{
        request.id, start, static_cast<std::int32_t>(request.command.size()) - start, {}};
    for (const std::string& option : *options)
        answer.suggestions.push_back({option, std::nullopt});
    frame_.clear();
    wire::protocol::varInt::write(frame_, play::CommandSuggestionsPacket::kId);
    answer.write(frame_);
    return queuePacket(frame_.readable());
}

void ClientSession::tell(std::string_view text) {
    if (!inPlay() || text.empty())
        return;
    tell(wire::text::miniMessage::parse(text.substr(0, 4096)));
}

void ClientSession::tell(const wire::text::Component& component) {
    if (!inPlay())
        return;
    frame_.clear();
    wire::protocol::varInt::write(frame_, play::SystemChatPacket::kId);
    if (legacyRaw_) {
        if (clientProtocol_ < wire::multiversion::protocolVersions::kV1_19)
            return;
        wire::protocol::writeString(frame_, wire::common::writeJson(wire::text::componentJson::serialize(component)));
        if (clientProtocol_ == wire::multiversion::protocolVersions::kV1_19)
            wire::protocol::varInt::write(frame_, 1);
        else
            wire::protocol::writeBoolean(frame_, false);
    } else {
        play::SystemChatPacket{component, false}.write(frame_);
    }
    static_cast<void>(queuePacket(frame_.readable()));
}

void ClientSession::kick(std::string_view reason) {
    kick(wire::text::miniMessage::parse(reason.empty() ? std::string_view{"Disconnected"} : reason.substr(0, 1024)));
}

void ClientSession::kick(const wire::text::Component& component) {
    if (!inPlay()) {
        if (closing_ || !profile_ || protocolState() != wire::protocol::ProtocolState::Login)
            return;
        closing_ = true;
        closeBackends();
        frame_.clear();
        wire::protocol::varInt::write(frame_, wire::protocol::login::LoginDisconnectPacket::kId);
        wire::protocol::login::LoginDisconnectPacket{component}.write(frame_);
        static_cast<void>(queuePacket(frame_.readable()));
        return;
    }
    closing_ = true;
    closeBackends();
    frame_.clear();
    wire::protocol::varInt::write(frame_, play::PlayDisconnectPacket::kId);
    if (legacyRaw_)
        wire::protocol::writeString(frame_, wire::common::writeJson(wire::text::componentJson::serialize(component)));
    else
        play::PlayDisconnectPacket{component}.write(frame_);
    static_cast<void>(queuePacket(frame_.readable()));
}

void ClientSession::startSecureChat() {
    chatGuard_.reset();
    if (!access_.policy || !profile_ || !online_ || clientProtocol_ != 0 || legacyRaw_ ||
        !access_.settings->general.enforceSecureProfile)
        return;
    auto services = access_.policy->services();
    if (services && services->canValidateProfileKeys())
        chatGuard_ = std::make_unique<SecureChatGuard>(profile_->id, std::move(services));
}

bool ClientSession::forwardAck(std::int32_t offset) {
    if (offset <= 0 || !backend() || recovering_)
        return true;
    wire::io::ByteBuffer ack;
    wire::protocol::varInt::write(ack, play::ChatAckPacket::kId);
    play::ChatAckPacket{offset}.write(ack);
    if (!toBackend(*backend(), ack.readable()))
        return false;
    backend()->expectWriteUntil(Clock::now() + std::chrono::milliseconds{settings_.writeTimeoutMs});
    backpressure();
    return true;
}

bool ClientSession::applyChatVerdict(const ChatVerdict& verdict) {
    if (verdict.kind == ChatVerdict::Kind::kKick)
        return kickClient(verdict.key, "Disconnected");
    if (verdict.notify)
        tell(wire::text::Component::translatable(verdict.key).color(wire::text::kRed));
    return forwardAck(verdict.ackOffset);
}

std::optional<bool> ClientSession::screenChat(std::int32_t id) {
    const bool chat = id == play::ChatMessagePacket::kId;
    const bool command = id == play::ChatCommandPacket::kId || id == play::SignedChatCommandPacket::kId;
    if (chatGuard_ && (id == play::ChatAckPacket::kId || id == play::ChatSessionUpdatePacket::kId)) {
        const auto verdict = chatGuard_->serverbound(id, frame_.readable(), wire::chat::nowMillis());
        if (verdict.kind != ChatVerdict::Kind::kForward)
            return applyChatVerdict(verdict);
        return std::nullopt;
    }
    if (!chat && !command)
        return std::nullopt;
    const auto& policy = *access_.settings;
    bool counted = true;
    wire::io::ByteBuffer view;
    if (command && !policy.limits.spamExcludedCommands.empty()) {
        view.writeBytes(frame_.readable());
        std::string name = wire::protocol::readString(view, 256);
        name.resize(name.find(' ') == std::string::npos ? name.size() : name.find(' '));
        std::ranges::transform(name, name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        counted =
            std::ranges::find(policy.limits.spamExcludedCommands, name) == policy.limits.spamExcludedCommands.end();
    }
    if (counted && !(chat ? chatSpam_ : commandSpam_).increment(Clock::now()) &&
        !(access_.isOperator && access_.isOperator(profile_->name)))
        return kickClient("spam", "Kicked for spamming");
    if (chatGuard_) {
        const auto verdict = chatGuard_->serverbound(id, frame_.readable(), wire::chat::nowMillis());
        if (verdict.kind != ChatVerdict::Kind::kForward)
            return applyChatVerdict(verdict);
    } else if (chat && policy.general.enforceSecureProfile && online_ && clientProtocol_ == 0) {
        view.clear();
        view.writeBytes(frame_.readable());
        const auto packet = play::ChatMessagePacket::read(view);
        if (packet && !packet->signature)
            return kickClient("unsigned-chat", "Received a chat packet with a missing or invalid signature.");
    }
    return std::nullopt;
}

std::string ClientSession::playerUuid() const { return profile_ ? profile_->id.toString() : std::string{}; }

} // namespace basalt::proxy::runtime::detail
