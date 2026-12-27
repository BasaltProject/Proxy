#include "BackendDial.hpp"
#include "BackendLogin.hpp"
#include "ClientSession.hpp"
#include "LoginShapes.hpp"
#include "RouteVersions.hpp"

#include <basalt/proxy/config/ProxyConfig.hpp>
#include <basalt/wire/common/json/Json.hpp>
#include <basalt/wire/multiversion/ProtocolVersions.hpp>
#include <basalt/wire/protocol/PacketFraming.hpp>
#include <basalt/wire/protocol/ProtocolBuffer.hpp>
#include <basalt/wire/protocol/VarInt.hpp>
#include <basalt/wire/protocol/configuration/ConfigurationPackets.hpp>
#include <basalt/wire/protocol/cookie/CookiePackets.hpp>
#include <basalt/wire/protocol/login/LoginPackets.hpp>
#include <basalt/wire/protocol/login/LoginPluginPackets.hpp>
#include <basalt/wire/protocol/play/BorderPackets.hpp>
#include <basalt/wire/protocol/play/CommandPackets.hpp>
#include <basalt/wire/protocol/play/PlayPackets.hpp>
#include <basalt/wire/protocol/play/UiPackets.hpp>
#include <basalt/wire/text/Serializers.hpp>

#include <algorithm>
#include <array>
#include <utility>

namespace basalt::proxy::runtime::detail {
namespace {
constexpr std::int32_t kConfigurationDisconnectId = 2;
constexpr std::size_t kMaxBossBars = 256;
constexpr std::size_t kMaxListedPlayers = 4096;
constexpr std::size_t kListRemoveBatch = 256;
constexpr std::int32_t kStartConfigurationId = 0x79;
} // namespace

bool ClientSession::answerKnownPacks() {
    frame_.clear();
    wire::protocol::varInt::write(frame_, wire::protocol::configuration::SelectKnownPacksPacket::kServerboundId);
    wire::protocol::configuration::SelectKnownPacksPacket{}.write(frame_);
    if (!toBackend(*backend(), frame_.readable()))
        return false;
    backpressure();
    backend()->expectWriteUntil(Clock::now() + std::chrono::milliseconds{settings_.writeTimeoutMs});
    backend()->expectReadUntil(Clock::now() + std::chrono::milliseconds{settings_.readTimeoutMs});
    return true;
}

bool ClientSession::relayBuffered() const {
    return (state_ == State::kPlay || state_ == State::kConfiguration) && backend() && !backendPaused_ &&
           !startingConfiguration_ && !bridgeHold_ && !closing_ && backend()->hasBufferedFrame();
}

bool ClientSession::backendReady(const wire::io::IoReady& event) {
    if (!backendEvent(event))
        return false;
    auto drain = event;
    drain.readable = drain.writable = drain.closed = false;
    for (std::size_t frames = 0; frames < kRelayBatch && relayBuffered(); ++frames)
        if (!backendEvent(drain))
            return false;
    if (!flushOutput())
        return false;
    backpressure();
    return (!closing_ || output_.readableBytes() != 0) && advancePreparedChange();
}

bool ClientSession::backendEvent(const wire::io::IoReady& event) {
    if (Clock::now() >= deadline())
        return timedOut(Clock::now());
    if (connectionStage_ == ConnectionStage::kConnecting && dial_ && event.handle == dial_->handle())
        return dial();
    if (activeBackend_ && candidateBackend_ && event.handle == candidateBackend_->handle())
        return candidateReady(event);
    if ((state_ != State::kBackendLogin && state_ != State::kCookieResponse && state_ != State::kLoginAck &&
         state_ != State::kConfiguration && state_ != State::kPlay) ||
        !backend() || event.handle != backend()->handle())
        return false;
    const bool closingCookie = state_ == State::kCookieResponse && !activeBackend_ && event.closed;
    if (backendPaused_ && event.closed && backend()->hasOutput() && !closingCookie)
        return false;
    if ((state_ == State::kLoginAck || startingConfiguration_) && event.closed)
        return false;
    auto sourceEvent = event;
    if (closingCookie) {
        backend()->cancelCookieRequest();
        sourceEvent.writable = false;
    }
    const bool readBackend = closingCookie || (!backendPaused_ && !startingConfiguration_ && !bridgeHold_ &&
                                               state_ != State::kLoginAck && state_ != State::kCookieResponse);
    auto packet = backend()->ready(sourceEvent, readBackend);
    backpressure();
    if (!packet) {
        if (closingCookie && packet.error() == BackendLoginError::kIo) {
            candidateBackend_.reset();
            backpressure();
            return true;
        }
        if (state_ == State::kPlay && activeBackend_ && packet.error() == BackendLoginError::kIo)
            return recoverBackend();
        if (state_ == State::kBackendLogin && !activeBackend_ && packet.error() == BackendLoginError::kIo) {
            candidateBackend_.reset();
            return route();
        }
        return false;
    }
    if (packet->empty())
        return true;
    const bool relay = state_ == State::kConfiguration || state_ == State::kPlay;
    if (!relay && packet->size() > BackendLogin::kLoginPacketLimit)
        return false;
    std::span<const std::uint8_t> bytes = *packet;
    if (relay && numbered(protocolState())) {
        if (ids_->apply(IdRenumbering::Flow::kBackendToSession, protocolState(), bytes, idIn_) !=
            IdRenumbering::Outcome::kRenumbered)
            return false;
        bytes = idIn_.readable();
    }
    if (relay && bridgeWait_ && state_ == State::kConfiguration)
        return bridgeBackendLogin(bytes);
    if (relay && upgrades(backend()->protocol()))
        return upgradeFrame(bytes);
    return backendFrame(bytes);
}

void ClientSession::trackBossBar(std::span<const std::uint8_t> body) {
    wire::io::ByteBuffer view;
    view.writeBytes(body);
    const auto uuid = view.readSpan(16);
    const auto action = wire::protocol::varInt::read(view);
    if (view.failed())
        return;
    std::array<std::uint8_t, 16> key{};
    std::ranges::copy(uuid, key.begin());
    const auto found = std::ranges::find(bossBars_, key);
    if (action == 0 && found == bossBars_.end() && bossBars_.size() < kMaxBossBars)
        bossBars_.push_back(key);
    else if (action == 1 && found != bossBars_.end())
        bossBars_.erase(found);
}

void ClientSession::trackPlayerList(std::int32_t id, std::span<const std::uint8_t> body) {
    namespace play = wire::protocol::play;
    if (id != play::PlayerInfoUpdatePacket::kId && id != play::PlayerInfoRemovePacket::kId)
        return;
    wire::io::ByteBuffer view;
    view.writeBytes(body);
    if (id == play::PlayerInfoUpdatePacket::kId) {
        const auto update = play::PlayerInfoUpdatePacket::read(view);
        if (!update || (update->actions & play::PlayerInfoUpdatePacket::kAddPlayer) == 0)
            return;
        for (const auto& entry : update->entries)
            if (listedPlayers_.size() < kMaxListedPlayers &&
                std::ranges::find(listedPlayers_, entry.uuid) == listedPlayers_.end())
                listedPlayers_.push_back(entry.uuid);
    } else if (const auto removed = play::PlayerInfoRemovePacket::read(view)) {
        for (const auto& uuid : removed->players)
            std::erase(listedPlayers_, uuid);
    }
}

bool ClientSession::clearClientState() {
    namespace play = wire::protocol::play;
    for (std::size_t from = 0; from < listedPlayers_.size(); from += kListRemoveBatch) {
        play::PlayerInfoRemovePacket packet;
        const auto to = std::min(listedPlayers_.size(), from + kListRemoveBatch);
        packet.players.assign(listedPlayers_.begin() + static_cast<std::ptrdiff_t>(from),
                              listedPlayers_.begin() + static_cast<std::ptrdiff_t>(to));
        wire::io::ByteBuffer out;
        wire::protocol::varInt::write(out, play::PlayerInfoRemovePacket::kId);
        packet.write(out);
        if (!queuePacket(out.readable()))
            return false;
    }
    listedPlayers_.clear();
    return clearBossBars();
}

bool ClientSession::clearBossBars() {
    for (const auto& key : bossBars_) {
        wire::io::ByteBuffer out;
        wire::protocol::varInt::write(out, wire::protocol::play::BossEventPacket::kId);
        out.writeBytes(key);
        wire::protocol::varInt::write(out, 1);
        if (!queuePacket(out.readable()))
            return false;
    }
    bossBars_.clear();
    return true;
}

bool ClientSession::backendFrame(std::span<const std::uint8_t> bytes) {
    frame_.clear();
    if (!frame_.tryReserve(bytes.size()))
        return false;
    frame_.writeBytes(bytes);
    const auto id = wire::protocol::varInt::read(frame_);
    if (frame_.failed())
        return false;
    switch (tap(frame_, false, id, bytes)) {
    case Tapped::kDrop:
        backend()->expectReadUntil(Clock::now() + std::chrono::milliseconds{settings_.readTimeoutMs});
        return true;
    case Tapped::kFailed:
        return false;
    default:
        break;
    }
    if (chatGuard_ && state_ == State::kPlay && id == wire::protocol::play::PlayerChatPacket::kId &&
        !chatGuard_->clientbound(id, frame_.readable()))
        return kickClient("too-many-pending-chats", "Too many pending chats");
    if (legacyClient() && state_ == State::kPlay) {
        if (id == wire::protocol::play::BossEventPacket::kId)
            trackBossBar(frame_.readable());
        else
            trackPlayerList(id, frame_.readable());
    }
    if (state_ == State::kLoginAck ||
        (state_ == State::kCookieResponse && id != wire::protocol::login::LoginDisconnectPacket::kId))
        return false;
    if (id == wire::protocol::cookie::RequestPacket::kLoginId && state_ == State::kBackendLogin) {
        auto action = backend()->requestCookie(frame_, cookieCache_);
        if (!action)
            return false;
        if (*action == BackendLogin::CookieAction::kCached) {
            backend()->expectWriteUntil(
                std::min(loginDeadline_, Clock::now() + std::chrono::milliseconds{settings_.writeTimeoutMs}));
            backpressure();
            return true;
        }
        return publishCookieRequest(*backend()) == CookiePublication::kPublished;
    }
    if (state_ == State::kConfiguration || state_ == State::kPlay) {
        if (id < 0)
            return false;
        if (id == (state_ == State::kConfiguration ? wire::protocol::configuration::KeepAlivePacket::kId
                                                   : wire::protocol::play::PlayKeepAlivePacket::kClientboundId))
            return backendChallenge();
        if (awaitingJoin_ && state_ == State::kPlay) {
            awaitingJoin_ = false;
            registerBungeeChannels();
            backpressure();
        }
        const bool shaped = !legacyRaw_;
        if (shaped && state_ == State::kPlay && uiBackendPacket(id)) {
            backend()->expectReadUntil(Clock::now() + std::chrono::milliseconds{settings_.readTimeoutMs});
            return true;
        }
        if (shaped && id == (state_ == State::kConfiguration ? 0x05 : 0x3f))
            return backendChallenge(true);
        const bool transfer =
            shaped && id == (state_ == State::kConfiguration ? 0x0c : wire::protocol::play::TransferPacket::kId);
        const bool terminal = transfer || (state_ == State::kConfiguration && id == kConfigurationDisconnectId) ||
                              (state_ == State::kPlay && id == wire::protocol::play::PlayDisconnectPacket::kId);
        if (transfer) {
            if (bytes.size() > kBufferCapacity / 2)
                return false;
            std::optional<wire::protocol::play::TransferPacket> destination;
            if (rawNow()) {
                // Before 26.4 a transfer carried no properties.
                destination.emplace();
                destination->host = wire::protocol::readString(frame_, 255);
                destination->port = wire::protocol::varInt::read(frame_);
                if (frame_.failed())
                    destination.reset();
            } else {
                destination = wire::protocol::play::TransferPacket::read(frame_);
            }
            if (!destination || frame_.readableBytes() != 0 || destination->host.empty() ||
                destination->host.size() > 255 || destination->port < 1 || destination->port > 65535 ||
                std::ranges::any_of(destination->host, [](unsigned char c) { return c <= 32 || c == 127; }))
                return false;
        } else if (terminal) {
            if (shaped && state_ == State::kPlay) {
                const auto kicked = wire::protocol::play::PlayDisconnectPacket::read(frame_);
                if (!kicked || frame_.readableBytes() != 0)
                    return false;
                const std::string plain = wire::text::toPlainText(kicked->reason);
                if (playerKick_ && profile_)
                    playerKick_(profile_->name, plain);
                if (!closing_ && !recovering_ && !startingConfiguration_ && activeBackend_ &&
                    ask(DecisionKind::kKick, {}, activeBackendName(), plain)) {
                    held_.assign(bytes.begin(), bytes.end());
                    kickDeciding_ = true;
                    if (!beginRecovery()) {
                        kickDeciding_ = false;
                        return false;
                    }
                    return true;
                }
            } else if (shaped &&
                       (!wire::protocol::play::PlayDisconnectPacket::read(frame_) || frame_.readableBytes() != 0))
                return false;
        } else if (shaped && state_ == State::kPlay && id == kStartConfigurationId) {
            releaseHold();
            if (startingConfiguration_ || frame_.readableBytes() != 0)
                return false;
            if (candidateBackend_ || connectionStage_ != ConnectionStage::kIdle)
                discardCandidate();
            startingConfiguration_ = true;
            uiLeavePlay();
        } else if (state_ == State::kConfiguration && id == wire::protocol::configuration::kFinishConfigurationId) {
            if (finishingConfiguration_ || frame_.readableBytes() != 0)
                return false;
            finishingConfiguration_ = true;
        } else if (state_ == State::kConfiguration && finishingConfiguration_) {
            return false;
        }
        if (state_ == State::kConfiguration && translation_ && !rawNow() &&
            clientProtocol_ < wire::multiversion::protocolVersions::kV1_20_5 &&
            id == wire::protocol::configuration::SelectKnownPacksPacket::kClientboundId)
            return answerKnownPacks();
        if (shaped && state_ == State::kPlay && playerCommandSpecs_ &&
            id == wire::protocol::play::CommandsPacket::kId) {
            if (!relayCommandTree(bytes))
                return false;
            backend()->expectReadUntil(Clock::now() + std::chrono::milliseconds{settings_.readTimeoutMs});
            return true;
        }
        if (id == (state_ == State::kConfiguration ? 0x01 : 0x19)) {
            const auto result = pluginMessage(true);
            if (result != PluginMessageResult::kRelay) {
                if (result == PluginMessageResult::kInvalid)
                    return false;
                backend()->expectReadUntil(Clock::now() + std::chrono::milliseconds{settings_.readTimeoutMs});
                return true;
            }
        }
        const auto packPushId = state_ == State::kConfiguration ? 0x09 : 0x53;
        const auto packPopId = state_ == State::kConfiguration ? 0x08 : 0x52;
        if (shaped && (id == packPushId || id == packPopId))
            return backendResourcePack(id == packPushId);
        if (shaped && clientProtocol_ == 0 && id == (state_ == State::kConfiguration ? 0x11 : 0x8d))
            return backendServerLinks(state_ == State::kConfiguration);
        const auto cookieRequestId = state_ == State::kConfiguration ? 0x00 : 0x16;
        const auto cookieStoreId = state_ == State::kConfiguration ? 0x0b : 0x7b;
        if (!shaped) {
        } else if (id == cookieRequestId) {
            auto request = wire::protocol::cookie::RequestPacket::read(frame_);
            if (!request || frame_.readableBytes() != 0 ||
                !pendingCookies_.add(request->key, cookieCache_.lookup(request->key).storeRevision,
                                     backend()->attempt()))
                return false;
        } else if (id == cookieStoreId) {
            auto store = wire::protocol::cookie::StorePacket::read(frame_);
            if (!store || frame_.readableBytes() != 0 ||
                !cookieCache_.store(store->key, std::span<const std::uint8_t>{store->payload}))
                return false;
        }
        if (!queuePacket(bytes))
            return false;
        backend()->expectReadUntil(Clock::now() + std::chrono::milliseconds{settings_.readTimeoutMs});
        if (legacyClient() && state_ == State::kConfiguration && finishingConfiguration_ &&
            id == wire::protocol::configuration::kFinishConfigurationId)
            return synthesizeClientPacket(wire::protocol::configuration::kFinishConfigurationId);
        if (terminal) {
            closing_ = true;
            closeBackends();
        }
        return true;
    }
    if (id == wire::protocol::login::LoginFinishedPacket::kId) {
        if (!profile_)
            return false;
        auto finished = backend()->acceptLogin(frame_);
        if (!finished)
            return false;
        if (!translateUncarried())
            return false;
        countTranslator(*backend());
        if (limboHandover_)
            return completeLimboHandover();
        if (resumed_) {
            // The client logged in with the previous process: only the server still waits for its acknowledgement.
            state_ = State::kLoginAck;
            return synthesizeClientPacket(wire::protocol::login::kLoginAcknowledgedId);
        }
        frame_.clear();
        if (compressionThreshold_ >= 0) {
            wire::protocol::varInt::write(frame_, wire::protocol::login::LoginCompressionPacket::kId);
            wire::protocol::login::LoginCompressionPacket{compressionThreshold_}.write(frame_);
            if (!queueLoginPacket(frame_.readable()))
                return false;
            if (clientProtocol_ != 0)
                compression_ = compressionThreshold_;
            frame_.clear();
        }
        wire::protocol::varInt::write(frame_, wire::protocol::login::LoginFinishedPacket::kId);
        if (clientProtocol_ != 0 && clientProtocol_ < wire::multiversion::protocolVersions::kV1_20_2) {
            writeLoginSuccess(frame_, clientProtocol_, *finished);
            if (!queueNative(frame_.readable()))
                return false;
            state_ = State::kLoginAck;
            return synthesizeClientPacket(wire::protocol::login::kLoginAcknowledgedId);
        }
        finished->options =
            compressionThreshold_ >= 0 ? wire::protocol::login::connectionOption::kCompression : std::uint8_t{0};
        finished->write(frame_);
        auto encoded = frame_.readable();
        std::vector<std::uint8_t> older;
        if (rawNow() && loginFinishedTail(clientProtocol_) != LoginFinishedTail::kOptions) {
            const auto tail = loginFinishedTail(clientProtocol_);
            older.assign(encoded.begin(), encoded.end() - (tail == LoginFinishedTail::kSessionId ? 1 : 17));
            if (tail == LoginFinishedTail::kStrictErrorsFlag)
                older.push_back(1);
            encoded = older;
        }
        if (!queueLoginPacket(encoded))
            return false;
        state_ = State::kLoginAck;
        if (legacyClient())
            return synthesizeClientPacket(wire::protocol::login::kLoginAcknowledgedId);
        return true;
    }
    if (id == wire::protocol::login::LoginPluginRequestPacket::kId) {
        if (!backend()->answerPluginQuery(frame_))
            return false;
        backpressure();
        backend()->expectWriteUntil(
            std::min(loginDeadline_, Clock::now() + std::chrono::milliseconds{settings_.writeTimeoutMs}));
        return true;
    }
    closing_ = true;
    if (id != wire::protocol::login::LoginDisconnectPacket::kId) {
        closeBackends();
        return refuseWith("unavailable", "No server is available right now. Please try again shortly.");
    }
    const auto reason = wire::protocol::readString(frame_);
    if (frame_.failed() || frame_.readableBytes() != 0 || !wire::common::parseJson(reason))
        return false;
    frame_.clear();
    if (!wire::protocol::packetFraming::writeUncompressed(frame_, bytes))
        return false;
    closeBackends();
    return queue(frame_.readable());
}

} // namespace basalt::proxy::runtime::detail
