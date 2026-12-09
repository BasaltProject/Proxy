#include "BackendLogin.hpp"

#include "LoginShapes.hpp"
#include "NativeForwarding.hpp"
#include "RelayCounters.hpp"
#include "RouteVersions.hpp"

#include <basalt/proxy/config/ProxyConfig.hpp>
#include <basalt/proxy/runtime/BuildInfo.hpp>
#include <basalt/wire/auth/LoginAuthentication.hpp>
#include <basalt/wire/auth/forwarding/LegacyForwarding.hpp>
#include <basalt/wire/common/logging/Logger.hpp>
#include <basalt/wire/multiversion/ProtocolVersions.hpp>
#include <basalt/wire/protocol/PacketFraming.hpp>
#include <basalt/wire/protocol/VarInt.hpp>
#include <basalt/wire/protocol/handshake/HandshakePacket.hpp>
#include <basalt/wire/protocol/login/LoginPackets.hpp>

#include <algorithm>
#include <array>
#include <atomic>

namespace basalt::proxy::runtime::detail {
namespace {
std::atomic<std::uint64_t> gNextSerial{1};
}

BackendLogin::BackendLogin(wire::io::TcpConnection connection, std::pmr::memory_resource& memory,
                           BackendAttempt attempt)
    : memory_(memory), attempt_(attempt), connection_(std::move(connection)), cookieKey_(0, memory), input_(0, memory),
      output_(0, memory), frame_(0, memory), wrapped_(0, memory),
      serial_(gNextSerial.fetch_add(1, std::memory_order_relaxed)) {
    allocationReady_ =
        input_.tryReserve(kReadCapacity) && output_.tryReserve(kCapacity) && frame_.tryReserve(kCapacity);
}

std::expected<void, BackendLoginError> BackendLogin::start(const config::BackendConfig& backend,
                                                           const wire::auth::SessionProfile& profile,
                                                           std::string_view virtualHost, std::uint16_t virtualPort,
                                                           std::string_view remoteAddress, std::uint16_t remotePort,
                                                           const NativeForwarding* native, std::int32_t speaks) {
    namespace protocol = wire::protocol;
    const std::int32_t version = speaks != 0 ? speaks : backend.protocol;
    if (!allocationReady_)
        return std::unexpected(BackendLoginError::kLimit);
    if (phase_ != Phase::kUnstarted || !resolveRoute(version, version) ||
        (backend.forwarding != wire::auth::forwarding::ForwardingMode::None &&
         backend.forwarding != wire::auth::forwarding::ForwardingMode::Velocity &&
         backend.forwarding != wire::auth::forwarding::ForwardingMode::Basalt &&
         !wire::auth::forwarding::isLegacyForwarding(backend.forwarding)))
        return std::unexpected(BackendLoginError::kUnsupported);
    if (backend.forwarding == wire::auth::forwarding::ForwardingMode::Velocity && backend.secret.empty())
        return std::unexpected(BackendLoginError::kUnsupported);
    if (backend.forwarding == wire::auth::forwarding::ForwardingMode::Basalt && (!native || native->proxyId.empty()))
        return std::unexpected(BackendLoginError::kUnsupported);
    if (!wire::auth::validLoginName(profile.name) || virtualHost.empty() ||
        virtualHost.size() > static_cast<std::size_t>(protocol::handshake::HandshakePacket::kMaxHostLength) ||
        virtualHost.find('\0') != std::string_view::npos)
        return std::unexpected(BackendLoginError::kMalformed);
    const std::string_view virtualHostText = virtualHost;
    std::optional<std::string> forwardedHost;
    if (wire::auth::forwarding::isLegacyForwarding(backend.forwarding)) {
        using Mode = wire::auth::forwarding::ForwardingMode;
        std::string_view tokenProperty;
        if (backend.forwarding == Mode::BungeeGuard)
            tokenProperty = wire::auth::forwarding::ProxyForwarding::kBungeeGuardProperty;
        else if (backend.forwarding == Mode::SafeNet)
            tokenProperty = backend.propertyName;
        if (backend.forwarding != Mode::BungeeCord && (tokenProperty.empty() || backend.secret.empty()))
            return std::unexpected(BackendLoginError::kUnsupported);
        forwardedHost = wire::auth::forwarding::legacy::encodeBounded(
            virtualHost, remoteAddress, profile.id, profile.properties, 32767, tokenProperty,
            tokenProperty.empty() ? std::string_view{} : std::string_view{backend.secret});
        if (!forwardedHost)
            return std::unexpected(BackendLoginError::kLimit);
        virtualHost = *forwardedHost;
    }
    if (!frame_.tryReserve(virtualHost.size() + 64) || !output_.tryReserve(virtualHost.size() + 128))
        return std::unexpected(BackendLoginError::kLimit);
    protocol::varInt::write(frame_, protocol::handshake::HandshakePacket::kId);
    protocol::handshake::HandshakePacket{version, std::string{virtualHost}, virtualPort,
                                         protocol::handshake::ClientIntent::Login}
        .write(frame_);
    if (!protocol::packetFraming::writeUncompressed(output_, frame_.readable()))
        return std::unexpected(BackendLoginError::kLimit);
    frame_.clear();
    protocol::varInt::write(frame_, protocol::login::LoginStartPacket::kId);
    writeLoginStart(frame_, version, profile.name, profile.id);
    if (!protocol::packetFraming::writeUncompressed(output_, frame_.readable()))
        return std::unexpected(BackendLoginError::kLimit);
    frame_.clear();
    backendConfig_ = &backend;
    protocol_ = version;
    profile_ = &profile;
    remoteAddress_ = remoteAddress;
    remotePort_ = remotePort;
    native_ = native;
    virtualHost_ = virtualHostText;
    virtualPort_ = virtualPort;
    phase_ = Phase::kLogin;
    return {};
}

BackendLogin::Clock::time_point BackendLogin::deadline(bool readingPaused) const {
    if (phase_ == Phase::kRetired)
        return Clock::time_point::max();
    return std::min({preparationDeadline_, writeDeadline_, readingPaused ? Clock::time_point::max() : readDeadline_});
}

void BackendLogin::expectWriteUntil(Clock::time_point deadline) {
    if (hasOutput())
        writeDeadline_ = std::min(writeDeadline_, deadline);
}

void BackendLogin::expectReadUntil(Clock::time_point deadline) { readDeadline_ = deadline; }

void BackendLogin::boundPreparation(Clock::time_point deadline) {
    if (phase_ == Phase::kLogin)
        preparationDeadline_ = std::min(preparationDeadline_, deadline);
}

void BackendLogin::retire() {
    connection_.close();
    cookieKey_ = wire::io::ByteBuffer{0, memory_};
    input_ = wire::io::ByteBuffer{0, memory_};
    output_ = wire::io::ByteBuffer{0, memory_};
    frame_ = wire::io::ByteBuffer{0, memory_};
    wrapped_ = wire::io::ByteBuffer{0, memory_};
    phase_ = Phase::kRetired;
    preparationDeadline_ = Clock::time_point::max();
    readDeadline_ = Clock::time_point::max();
    writeDeadline_ = Clock::time_point::max();
}

bool BackendLogin::inLogin() const { return phase_ == Phase::kLogin || phase_ == Phase::kLoginAccepted; }

bool BackendLogin::defersOptions() const { return protocol_ > wire::multiversion::protocolVersions::kV26_3; }

std::expected<void, BackendLoginError> BackendLogin::exchangeKey(wire::io::ByteBuffer& packet) {
    namespace protocol = wire::protocol;
    const auto offer = protocol::login::ExchangeKeyPacket::read(packet);
    if (!offer || packet.readableBytes() != 0 || phase_ != Phase::kLogin || sessionKeys_ || encryptor_)
        return std::unexpected(BackendLoginError::kMalformed);
    // An online-mode backend wants the player's own session token, which no proxy holds.
    if (offer->shouldAuthenticate)
        return std::unexpected(BackendLoginError::kUnsupported);
    const auto exchange = wire::auth::KeyExchange::generate();
    if (!exchange)
        return std::unexpected(BackendLoginError::kIo);
    sessionKeys_ = exchange->asClient(offer->publicKey, {.protocol = protocol_,
                                                         .salt = offer->salt,
                                                         .authenticate = false,
                                                         .serverName = offer->serverId,
                                                         .clientName = profile_->name});
    if (!sessionKeys_)
        return std::unexpected(BackendLoginError::kMalformed);
    const auto own = exchange->publicKeyDer();
    wire::io::ByteBuffer reply;
    protocol::varInt::write(reply, protocol::login::ExchangeReplyPacket::kId);
    protocol::login::ExchangeReplyPacket{{own.begin(), own.end()}, sessionKeys_->signature}.write(reply);
    return queue(reply.readable());
}

std::expected<void, BackendLoginError> BackendLogin::applyOptions(wire::io::ByteBuffer& packet) {
    namespace protocol = wire::protocol;
    namespace option = protocol::login::connectionOption;
    const auto apply = protocol::login::ApplyOptionsPacket::read(packet);
    if (!apply || packet.readableBytes() != 0 || phase_ != Phase::kLogin || input_.readableBytes() != 0)
        return std::unexpected(BackendLoginError::kMalformed);
    const bool encrypts = (apply->options & option::kEncryption) != 0;
    const bool compresses = (apply->options & option::kCompression) != 0;
    if ((encrypts && !sessionKeys_) || (compresses && !offeredCompression_))
        return std::unexpected(BackendLoginError::kMalformed);
    if (encrypts) {
        const auto& inbound = sessionKeys_->serverToClient;
        decryptor_ = wire::auth::Cfb8Cipher::create(inbound.key, inbound.iv);
        if (!decryptor_)
            return std::unexpected(BackendLoginError::kIo);
    }
    if (compresses)
        compression_ = offeredCompression_;
    const std::array<std::uint8_t, 1> applied{protocol::login::kOptionsAppliedId};
    if (auto queued = queue(applied); !queued)
        return queued;
    if (encrypts) {
        const auto& outbound = sessionKeys_->clientToServer;
        encryptor_ = wire::auth::Cfb8Cipher::create(outbound.key, outbound.iv);
        sessionKeys_.reset();
        if (!encryptor_)
            return std::unexpected(BackendLoginError::kIo);
    }
    if (compresses)
        outCompression_ = offeredCompression_;
    return {};
}

bool BackendLogin::advance(Phase from, Phase to) {
    if (phase_ != from)
        return false;
    phase_ = to;
    return true;
}

bool BackendLogin::acknowledgeLogin() {
    if (!advance(Phase::kLoginAccepted, Phase::kConfiguration))
        return false;
    outCompression_ = compression_;
    backendConfig_ = nullptr;
    profile_ = nullptr;
    remoteAddress_ = {};
    return true;
}

bool BackendLogin::beginConfiguration() { return advance(Phase::kPlay, Phase::kConfiguration); }

bool BackendLogin::finishConfiguration() {
    if (!advance(Phase::kConfiguration, Phase::kPlay))
        return false;
    preparationDeadline_ = Clock::time_point::max();
    return true;
}

std::size_t BackendLogin::allocated() const {
    return cookieKey_.capacity() + input_.capacity() + output_.capacity() + frame_.capacity() + wrapped_.capacity();
}

bool BackendLogin::bufferedPacket() const {
    std::uint32_t length = 0;
    for (std::size_t i = 0; i < std::min<std::size_t>(3, input_.readableBytes()); ++i) {
        const auto byte = input_.peekByte(i);
        length |= static_cast<std::uint32_t>(byte & 0x7fU) << (7 * i);
        if ((byte & 0x80U) == 0)
            return input_.readableBytes() - i - 1 >= length;
    }
    return false;
}

wire::io::IoInterest BackendLogin::interest(bool read) const {
    if (phase_ == Phase::kRetired)
        return {false, false};
    read = read && !hasCookieRequest();
    return {read, hasOutput() || (read && bufferedPacket())};
}

std::expected<void, BackendLoginError> BackendLogin::queue(std::span<const std::uint8_t> packet,
                                                           std::size_t loginLimit) {
    if (phase_ == Phase::kUnstarted || phase_ == Phase::kRetired || packet.empty())
        return std::unexpected(BackendLoginError::kMalformed);
    if (envelopeActive_) {
        wrapped_.clear();
        if (!wrapped_.tryReserve(packet.size() + 1))
            return std::unexpected(BackendLoginError::kLimit);
        wrapped_.writeByte(wire::protocol::sessionEnvelope::kDataFrameKind);
        wrapped_.writeBytes(packet);
        packet = wrapped_.readable();
    }
    output_.discardReadBytes();
    const auto maximum = outCompression_ ? wire::protocol::packetFraming::kMaxUncompressedSize
                                         : wire::protocol::packetFraming::kMaxFrameSize;
    if (packet.size() > static_cast<std::size_t>(maximum))
        return std::unexpected(BackendLoginError::kLimit);
    const auto room = packet.size() + packet.size() / 1000 + 64;
    if ((inLogin() && (output_.writerIndex() > loginLimit || room > loginLimit - output_.writerIndex())) ||
        !output_.tryReserve(room))
        return std::unexpected(BackendLoginError::kLimit);
    const auto offset = output_.writerIndex();
    auto written = outCompression_ ? wire::protocol::packetFraming::writeCompressed(output_, packet, *outCompression_)
                                   : wire::protocol::packetFraming::writeUncompressed(output_, packet);
    if (!written)
        return std::unexpected(BackendLoginError::kLimit);
    if (encryptor_)
        encryptor_->encrypt(output_.mutableSpan(offset));
    relayCounters().towardBackends.fetch_add(packet.size(), std::memory_order_relaxed);
    return {};
}

void BackendLogin::flushOpportunistically() {
    if (output_.readableBytes() == 0 || phase_ == Phase::kUnstarted || phase_ == Phase::kRetired)
        return;
    const auto written = connection_.writeSome(output_.readable());
    if (!written)
        return;
    output_.skip(*written);
    if (output_.readableBytes() == 0) {
        output_.clear();
        writeDeadline_ = Clock::time_point::max();
    }
}

std::expected<std::span<const std::uint8_t>, BackendLoginError> BackendLogin::ready(const wire::io::IoReady& event,
                                                                                    bool readEnabled) {
    if (phase_ == Phase::kUnstarted || phase_ == Phase::kRetired)
        return std::unexpected(BackendLoginError::kMalformed);
    if (output_.readableBytes() != 0 && event.writable) {
        auto written = connection_.writeSome(output_.readable());
        if (!written && written.error().kind != wire::io::SocketError::Kind::WouldBlock)
            return std::unexpected(BackendLoginError::kIo);
        if (written)
            output_.skip(*written);
        if (output_.readableBytes() == 0) {
            output_.clear();
            writeDeadline_ = Clock::time_point::max();
        }
    }
    if (hasCookieRequest() && event.closed)
        return std::unexpected(BackendLoginError::kIo);
    if (!readEnabled || hasCookieRequest())
        return std::span<const std::uint8_t>{};
    if (!bufferedPacket() && (event.readable || event.closed)) {
        thread_local std::array<std::uint8_t, kReadCapacity> chunk;
        const auto room = input_.capacity() - input_.writerIndex();
        if (room == 0)
            return std::unexpected(BackendLoginError::kLimit);
        auto read = connection_.read(std::span{chunk}.first(std::min(room, chunk.size())));
        if (!read && read.error().kind != wire::io::SocketError::Kind::WouldBlock)
            return std::unexpected(BackendLoginError::kIo);
        if (read && *read == 0)
            return std::unexpected(BackendLoginError::kIo);
        if (read && decryptor_)
            decryptor_->decrypt(std::span{chunk}.first(*read));
        if (read)
            input_.writeBytes(std::span{chunk}.first(*read));
    }
    // Consume compression control before decoding any coalesced following frame.
    while (true) {
        const auto hint = wire::protocol::packetFraming::inspectFrame(
            input_.readable(), compression_.has_value(),
            inLogin() ? kLoginPacketLimit : wire::protocol::packetFraming::kMaxUncompressedSize, compression_);
        if (!hint)
            return std::unexpected(hint.error() == wire::protocol::FramingError::FrameTooBig
                                       ? BackendLoginError::kLimit
                                       : BackendLoginError::kMalformed);
        if (!*hint)
            return std::span<const std::uint8_t>{};
        const auto sizes = **hint;
        if (inLogin() && sizes.frameBytes > kLoginPacketLimit + 8)
            return std::unexpected(BackendLoginError::kLimit);
        if (sizes.frameBytes > input_.capacity() && !input_.tryReserve(sizes.frameBytes - input_.writerIndex()))
            return std::unexpected(BackendLoginError::kLimit);
        if (!sizes.complete)
            return std::span<const std::uint8_t>{};
        frame_.clear();
        if (!sizes.packetBytes || (*sizes.packetBytes > frame_.capacity() && !frame_.tryReserve(*sizes.packetBytes)))
            return std::unexpected(BackendLoginError::kLimit);
        const auto packet =
            wire::protocol::packetFraming::tryReadFrame(input_, compression_.has_value(), frame_, compression_);
        if (!packet)
            return std::unexpected(BackendLoginError::kMalformed);
        input_.discardReadBytes();
        if (!*packet)
            return std::span<const std::uint8_t>{};
        if (envelope_) {
            const auto outcome = envelope_->receive(frame_.readable());
            if (outcome.closed) {
                disconnectMessage_ = outcome.message;
                return std::unexpected(outcome.message.empty() ? BackendLoginError::kMalformed
                                                               : BackendLoginError::kIo);
            }
            if (outcome.packet.empty()) {
                frame_.clear();
                wire::common::Logger{"Proxy"}.debug(
                    [] { return std::string{"The server accepted the session envelope."}; });
                continue;
            }
            frame_.skip(static_cast<std::size_t>(outcome.packet.data() - frame_.readable().data()));
        }
        const auto body = frame_.readable();
        const auto id = wire::protocol::varInt::read(frame_);
        if (frame_.failed())
            return std::unexpected(BackendLoginError::kMalformed);
        if (inLogin() && defersOptions() &&
            (id == wire::protocol::login::ExchangeKeyPacket::kId ||
             id == wire::protocol::login::ApplyOptionsPacket::kId)) {
            const auto handled =
                id == wire::protocol::login::ExchangeKeyPacket::kId ? exchangeKey(frame_) : applyOptions(frame_);
            if (!handled)
                return std::unexpected(handled.error());
            frame_.clear();
            continue;
        }
        if (!inLogin() || id != wire::protocol::login::LoginCompressionPacket::kId) {
            return body;
        }
        auto compression = wire::protocol::login::LoginCompressionPacket::read(frame_);
        if (!compression || frame_.readableBytes() != 0 || compressionNegotiated_)
            return std::unexpected(BackendLoginError::kMalformed);
        compressionNegotiated_ = true;
        if (compression->threshold >= 0)
            offeredCompression_ = compression->threshold;
        if (!defersOptions())
            compression_ = outCompression_ = offeredCompression_;
    }
}

} // namespace basalt::proxy::runtime::detail
