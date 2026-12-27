#include "BackendRoutes.hpp"
#include "ClientSession.hpp"
#include "LoginShapes.hpp"
#include "RouteVersions.hpp"
#include "antibot/TcpProbe.hpp"

#include <basalt/proxy/config/ProxyConfig.hpp>
#include <basalt/proxy/runtime/BuildInfo.hpp>
#include <basalt/wire/auth/KeyExchange.hpp>
#include <basalt/wire/auth/SessionKeyPair.hpp>
#include <basalt/wire/protocol/PacketFraming.hpp>
#include <basalt/wire/protocol/VarInt.hpp>
#include <basalt/wire/protocol/configuration/ConfigurationPackets.hpp>
#include <basalt/wire/protocol/handshake/HandshakePacket.hpp>
#include <basalt/wire/protocol/login/LoginPackets.hpp>
#include <basalt/wire/protocol/status/StatusPackets.hpp>
#include <basalt/wire/text/MiniMessage.hpp>

#include <algorithm>
#include <array>

namespace basalt::proxy::runtime::detail {

/// Everything a client sends before it has a backend: handshake, login start, encryption response and status.
bool ClientSession::refuseMiniMessage(std::string_view text) {
    closing_ = true;
    frame_.clear();
    if (resumed_) {
        wire::protocol::varInt::write(frame_, wire::protocol::configuration::ConfigurationDisconnectPacket::kId);
        wire::protocol::configuration::ConfigurationDisconnectPacket{
            wire::text::miniMessage::parse(text.substr(0, 2048))}
            .write(frame_);
        return queuePacket(frame_.readable());
    }
    wire::protocol::varInt::write(frame_, wire::protocol::login::LoginDisconnectPacket::kId);
    wire::protocol::login::LoginDisconnectPacket{wire::text::miniMessage::parse(text.substr(0, 2048))}.write(frame_);
    return queuePacket(frame_.readable());
}

bool ClientSession::refuseWith(std::string_view key, std::string_view fallback) {
    const std::string text = kickText_ ? kickText_(key, {}) : std::string{};
    return text.empty() ? refuse(fallback) : refuseMiniMessage(text);
}

bool ClientSession::refuse(std::string_view text) {
    closing_ = true;
    frame_.clear();
    if (resumed_) {
        wire::protocol::varInt::write(frame_, wire::protocol::configuration::ConfigurationDisconnectPacket::kId);
        wire::protocol::configuration::ConfigurationDisconnectPacket{wire::text::Component::text(std::string{text})}
            .write(frame_);
        return queuePacket(frame_.readable());
    }
    wire::protocol::varInt::write(frame_, wire::protocol::login::LoginDisconnectPacket::kId);
    wire::protocol::login::LoginDisconnectPacket{wire::text::Component::text(std::string{text})}.write(frame_);
    return queuePacket(frame_.readable());
}

bool ClientSession::queueKeyRequest() {
    namespace protocol = wire::protocol;
    frame_.clear();
    if (clientProtocol_ == 0) {
        std::array<std::uint8_t, 8> salt{};
        keyExchange_ = wire::auth::KeyExchange::generate();
        if (!keyExchange_ || !wire::auth::randomBytes(salt))
            return false;
        std::uint64_t value = 0;
        for (const auto byte : salt)
            value = (value << 8) | byte;
        keySalt_ = static_cast<std::int64_t>(value);
        const auto key = keyExchange_->publicKeyDer();
        protocol::varInt::write(frame_, protocol::login::ExchangeKeyPacket::kId);
        protocol::login::ExchangeKeyPacket{keySalt_, "server", {key.begin(), key.end()}, true}.write(frame_);
    } else {
        if (publicKey_.empty() || !wire::auth::randomBytes(challenge_))
            return false;
        protocol::login::HelloPacket hello{.serverId = "",
                                           .publicKey = {publicKey_.begin(), publicKey_.end()},
                                           .challenge = {challenge_.begin(), challenge_.end()},
                                           .shouldAuthenticate = true};
        protocol::varInt::write(frame_, protocol::login::HelloPacket::kId);
        writeEncryptionRequest(frame_, clientProtocol_, hello);
    }
    output_.discardReadBytes();
    if (frame_.readableBytes() + 3 > kBufferCapacity - output_.writerIndex())
        return false;
    if (output_.readableBytes() == 0)
        writeDeadline_ = Clock::now() + std::chrono::milliseconds{settings_.writeTimeoutMs};
    return protocol::packetFraming::writeUncompressed(output_, frame_.readable()).has_value();
}

bool ClientSession::exchangeReply() {
    const auto reply = wire::protocol::login::ExchangeReplyPacket::read(frame_);
    if (!reply || frame_.readableBytes() != 0 || output_.readableBytes() != 0)
        return false;
    sessionKeys_ =
        keyExchange_->asServer(reply->publicKey, {.protocol = nativeProtocol_, .salt = keySalt_, .clientName = name_});
    keyExchange_.reset();
    if (!sessionKeys_ || !wire::auth::sameSignature(sessionKeys_->signature, reply->signature))
        return false;
    profileLocal_ = localBuffers_.acquire(kAuthenticationBytes);
    if (!profileLocal_)
        return false;
    wire::auth::OnlineLoginRequest request{name_,         checkAddress_ ? clientAddress() : std::string{}, {}, {}, {},
                                           loginDeadline_};
    authentication_ = authenticate_({std::move(request), sessionKeys_->sessionHash});
    if (!authentication_)
        return false;
    state_ = State::Authenticating;
    return true;
}

bool ClientSession::optionsApplied() {
    if (frame_.readableBytes() != 0 || input_.readableBytes() != 0 || output_.readableBytes() != 0)
        return false;
    const bool ciphered = useCiphers(sessionKeys_->clientToServer.key, sessionKeys_->clientToServer.iv,
                                     sessionKeys_->serverToClient.key, sessionKeys_->serverToClient.iv);
    sessionKeys_.reset();
    return ciphered && admit();
}

bool ClientSession::admit() {
    if (playerLogin_)
        if (const auto turnedAway = playerLogin_(profile_->name, profile_->id.toString(), clientAddress()))
            return refuseMiniMessage(*turnedAway);
    return afterLogin();
}

bool ClientSession::preLoginPacket(std::int32_t id) {
    namespace protocol = wire::protocol;
    if (state_ == State::Handshake) {
        if (id != protocol::handshake::HandshakePacket::kId)
            return false;
        const auto hello = protocol::handshake::HandshakePacket::read(frame_);
        if (!hello || frame_.readableBytes() != 0 || hello->hostName.empty() ||
            hello->hostName.find('\0') != std::string::npos)
            return false;
        if (access_.policy &&
            access_.policy->antibot.handshake(origin(), hello->hostName, hello->protocolVersion, Clock::now()).action ==
                antibot::Action::kDeny)
            return false;
        if (hello->intent == protocol::handshake::ClientIntent::Status) {
            if (access_.policy && !access_.policy->admission.reclassifyAsStatus(Clock::now()))
                return false;
            virtualHost_ = hello->hostName;
            statusProtocol_ = hello->protocolVersion;
            state_ = State::StatusRequest;
        } else if ((hello->intent == protocol::handshake::ClientIntent::Login ||
                    (hello->intent == protocol::handshake::ClientIntent::Transfer &&
                     (acceptTransfers_ ||
                      (access_.policy && access_.policy->antibot.transferExpected(origin(), Clock::now()))))) &&
                   (canonicalProtocol(hello->protocolVersion) == buildInfo::kProtocolVersion ||
                    translatedClientVerified(hello->protocolVersion) || backendVerified(hello->protocolVersion))) {
            if (canonicalProtocol(hello->protocolVersion) == buildInfo::kProtocolVersion)
                nativeProtocol_ = hello->protocolVersion;
            const auto candidates = routes_->select(hello->hostName);
            if (!candidates.empty() && std::ranges::none_of(candidates, [&](std::size_t target) {
                    return routeAllowed(hello->protocolVersion, (*backends_)[target]);
                }))
                return refuseWith("no-compatible-server", "No server here can take your game version.");
            if (canonicalProtocol(hello->protocolVersion) != buildInfo::kProtocolVersion) {
                clientProtocol_ = hello->protocolVersion;
                auto chain = wire::multiversion::java::javaTranslators::chainFor(hello->protocolVersion);
                if (!chain)
                    return false;
                const auto reaches = [&](std::int32_t protocol) {
                    return std::ranges::any_of(candidates, [&](std::size_t target) {
                        return speaksTo((*backends_)[target], hello->protocolVersion) == protocol;
                    });
                };
                const bool rawRoute = backendVerified(hello->protocolVersion) && reaches(hello->protocolVersion);
                const bool translatedRoute = reaches(buildInfo::kProtocolVersion);
                if (rawRoute) {
                    ids_ = std::make_unique<IdRenumbering>(std::move(chain));
                    if (hello->protocolVersion < wire::multiversion::protocolVersions::kV1_20_2) {
                        translation_ = wire::multiversion::java::javaTranslators::chainFor(hello->protocolVersion);
                        legacyRaw_ = translation_ != nullptr;
                        if (!legacyRaw_)
                            return false;
                    } else if (translatedRoute && translatedClientVerified(hello->protocolVersion)) {
                        translation_ = wire::multiversion::java::javaTranslators::chainFor(hello->protocolVersion);
                    }
                } else {
                    translation_ = std::move(chain);
                }
            }
            state_ = State::LoginStart;
            virtualHost_ = hello->hostName;
            virtualPort_ = hello->port;
            targets_ = candidates;
            loginDeadline_ = Clock::now() + std::chrono::milliseconds{settings_.loginTimeoutMs};
            readDeadline_ = loginDeadline_;
            return true;
        } else if (hello->intent == protocol::handshake::ClientIntent::Login) {
            return refuseWith("unsupported-version", "Your game version is not supported on this network.");
        } else {
            return false;
        }
    } else if (state_ == State::LoginStart) {
        if (id != protocol::login::LoginStartPacket::kId)
            return false;
        auto loginName = readClientLoginName(
            translation_ || clientProtocol_ == 0 ? buildInfo::kProtocolVersion : clientProtocol_, frame_);
        if (!loginName || !wire::auth::validLoginName(*loginName))
            return false;
        if (access_.policy) {
            if (!access_.settings->allowsName(*loginName))
                return refuseWith("invalid-name", "Invalid characters in username");
            if (access_.policy->gate.throttleLogin(clientAddress(), access_.settings->network.connectionThrottleMs,
                                                   Clock::now()))
                return refuseWith("connection-throttled", "Connection throttled! Please wait before reconnecting.");
        }
        if (access_.policy) {
            const auto antibotConfig = access_.policy->antibot.config();
            if (antibotConfig->tcpEnabled)
                if (const auto facts = antibot::probeTcp(connection_.nativeHandle())) {
                    const auto& c = *antibotConfig;
                    const bool odd =
                        (c.tcpMinMss > 0 && facts->mss > 0 && facts->mss < static_cast<std::uint32_t>(c.tcpMinMss)) ||
                        (c.tcpMaxRetransmits > 0 &&
                         facts->retransmits > static_cast<std::uint32_t>(c.tcpMaxRetransmits)) ||
                        (c.tcpMaxRttMs > 0 && facts->rttMicros > static_cast<std::uint32_t>(c.tcpMaxRttMs) * 1000U);
                    if (odd)
                        access_.policy->antibot.penalize(origin(), c.tcpScore, Clock::now());
                }
            const auto verdict = access_.policy->antibot.login(
                origin(), *loginName,
                !antibot::LimboAssets::serves(clientProtocol_ != 0 ? clientProtocol_ : buildInfo::kProtocolVersion),
                Clock::now());
            if (verdict.action == antibot::Action::kDeny)
                return refuseAntibot(verdict.reason == antibot::Reason::kBanned        ? "antibot-banned"
                                     : verdict.reason == antibot::Reason::kLegacy      ? "antibot-legacy"
                                     : verdict.reason == antibot::Reason::kPassthrough ? "antibot-rejoin"
                                     : verdict.reason == antibot::Reason::kBusy        ? "antibot-retry"
                                                                                       : "antibot-denied");
            pendingLimbo_ = verdict.action;
        }
        name_ = std::move(*loginName);
        if (loadingMessage_) {
            if (const auto message = loadingMessage_()) {
                closing_ = true;
                frame_.clear();
                protocol::varInt::write(frame_, protocol::login::LoginDisconnectPacket::kId);
                protocol::login::LoginDisconnectPacket{wire::text::miniMessage::parse(*message)}.write(frame_);
                return queuePacket(frame_.readable());
            }
        }
        if (!online_) {
            profile_ = wire::auth::SessionProfile{wire::common::Uuid::offlinePlayer(name_), name_, {}};
            return admit();
        }
        if (settings_.sessionBufferBytes < kBufferBytes + kAuthenticationBytes || !queueKeyRequest())
            return false;
        state_ = State::Key;
        return true;
    } else if (state_ == State::Key) {
        if (keyExchange_)
            return id == protocol::login::ExchangeReplyPacket::kId && exchangeReply();
        if (id != protocol::login::KeyPacket::kId)
            return false;
        auto key = readEncryptionResponse(
            translation_ || clientProtocol_ == 0 ? buildInfo::kProtocolVersion : clientProtocol_, frame_);
        if (!key || frame_.readableBytes() != 0 || key->encryptedSecret.size() != 128 ||
            key->encryptedChallenge.size() != 128 || output_.readableBytes() != 0)
            return false;
        wire::auth::OnlineLoginRequest request{name_,
                                               checkAddress_ ? clientAddress() : std::string{},
                                               challenge_,
                                               std::move(key->encryptedSecret),
                                               std::move(key->encryptedChallenge),
                                               loginDeadline_};
        profileLocal_ = localBuffers_.acquire(kAuthenticationBytes);
        if (!profileLocal_)
            return false;
        authentication_ = authenticate_({std::move(request), {}});
        if (!authentication_)
            return false;
        state_ = State::Authenticating;
        return true;
    } else if (state_ == State::kApplyingOptions) {
        return id == protocol::login::kOptionsAppliedId && optionsApplied();
    } else if (state_ == State::StatusRequest) {
        if (id != protocol::status::kStatusRequestId || frame_.readableBytes() != 0 || !status_)
            return false;
        if (access_.policy && !access_.policy->antibot.statusAllowed(origin(), Clock::now()))
            return false;
        if (statusPing_)
            statusPing_(virtualHost_, statusProtocol_);
        if (ask(DecisionKind::kPing, {}, {}, std::to_string(statusProtocol_))) {
            deciding_ = true;
            return true;
        }
        const std::vector<std::uint8_t> answer = status_(statusProtocol_, virtualHost_, clientAddress(), nullptr);
        if (answer.empty() || !queueOrdered(answer))
            return false;
        state_ = State::Ping;
    } else {
        if (id != protocol::status::PingPacket::kId)
            return false;
        const auto ping = protocol::status::PingPacket::read(frame_);
        if (!ping || frame_.readableBytes() != 0)
            return false;
        frame_.clear();
        protocol::varInt::write(frame_, protocol::status::PingPacket::kId);
        ping->write(frame_);
        // An opaque eight-byte pong, framed without allocating a staging buffer.
        std::array<std::uint8_t, 10> pong{};
        pong[0] = 9;
        std::ranges::copy(frame_.readable(), pong.begin() + 1);
        closing_ = true;
        return queueOrdered(pong);
    }
    readDeadline_ = Clock::now() + std::chrono::milliseconds{settings_.readTimeoutMs};
    return true;
}

} // namespace basalt::proxy::runtime::detail
