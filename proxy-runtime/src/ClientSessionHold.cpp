#include "BackendLogin.hpp"
#include "BackendRoutes.hpp"
#include "ClientSession.hpp"

#include <basalt/proxy/config/ProxyConfig.hpp>
#include <basalt/wire/holder/Link.hpp>
#include <basalt/wire/protocol/PacketFraming.hpp>
#include <basalt/wire/protocol/ProtocolBuffer.hpp>
#include <basalt/wire/protocol/VarInt.hpp>
#include <basalt/wire/protocol/configuration/ConfigurationPackets.hpp>

#include <algorithm>

namespace basalt::proxy::runtime::detail {
namespace {

namespace holder = wire::holder;

// Bumped whenever the layout changes: a build that cannot read what an older one left lets the client go.
constexpr std::uint8_t kResumeLayout = 1;
constexpr std::int32_t kStartConfigurationPlayId = 0x79;
constexpr std::int32_t kConfigurationAcknowledgedPlayId = 0x10;
constexpr std::int64_t kHolderKeepAliveToken = 0x484F'4C44'4552;
constexpr std::int32_t kMaxText = 32767;
constexpr std::int32_t kMaxProperties = 16;
constexpr std::int32_t kMaxSettings = 1024;

} // namespace

void ClientSession::publishHold() {
    // Only a client whose packets this build reads as they are; compressing everything would hide the acknowledgement.
    if (!supervised_ || !profile_ || !activeBackend_ || clientProtocol_ != 0 || translation_ || ids_ || legacyRaw_ ||
        compression_ == 0)
        return;
    const auto framed = [this](std::int32_t id, bool keepAlive) {
        wire::io::ByteBuffer body;
        wire::protocol::varInt::write(body, id);
        if (keepAlive)
            wire::protocol::configuration::KeepAlivePacket{.keepAliveId = kHolderKeepAliveToken}.write(body);
        wire::io::ByteBuffer out;
        const bool written =
            compression_
                ? wire::protocol::packetFraming::writeCompressed(out, body.readable(), *compression_).has_value()
                : wire::protocol::packetFraming::writeUncompressed(out, body.readable()).has_value();
        const auto bytes = out.readable();
        return written ? std::vector<std::uint8_t>(bytes.begin(), bytes.end()) : std::vector<std::uint8_t>{};
    };
    wire::io::ByteBuffer resume;
    resume.writeByte(kResumeLayout);
    wire::protocol::writeString(resume, profile_->name);
    wire::protocol::writeUuid(resume, profile_->id);
    wire::protocol::varInt::write(resume, static_cast<std::int32_t>(profile_->properties.size()));
    for (const auto& property : profile_->properties) {
        wire::protocol::writeString(resume, property.name);
        wire::protocol::writeString(resume, property.value);
        wire::protocol::writeBoolean(resume, property.signature.has_value());
        wire::protocol::writeString(resume, property.signature.value_or(""));
    }
    wire::protocol::writeString(resume, virtualHost_);
    wire::protocol::varInt::write(resume, virtualPort_);
    wire::protocol::writeString(resume, clientAddress());
    wire::protocol::varInt::write(resume, clientPort());
    wire::protocol::varInt::write(resume, nativeProtocol_);
    wire::protocol::varInt::write(resume, compression_.value_or(-1));
    wire::protocol::writeString(resume, (*backends_)[activeBackend_->attempt().target].name);
    const auto settings = clientSettings_.readable();
    wire::protocol::varInt::write(resume, static_cast<std::int32_t>(settings.size()));
    resume.writeBytes(settings);
    const auto blob = resume.readable();
    const holder::Hold hold{.reconfigure = framed(kStartConfigurationPlayId, false),
                            .acknowledged = framed(kConfigurationAcknowledgedPlayId, false),
                            .keepAlive = framed(wire::protocol::configuration::KeepAlivePacket::kId, true),
                            .keepAliveReply = framed(wire::protocol::configuration::KeepAlivePacket::kId, true),
                            .resume = {blob.begin(), blob.end()}};
    static_cast<void>(queueOrdered(holder::encodeHold(hold)));
}

void ClientSession::releaseHold() {
    if (supervised_)
        static_cast<void>(queueOrdered(holder::encodeRelease()));
}

bool ClientSession::useCiphers(std::span<const std::uint8_t> inboundKey, std::span<const std::uint8_t> inboundIv,
                               std::span<const std::uint8_t> outboundKey, std::span<const std::uint8_t> outboundIv) {
    if (!supervised_) {
        decryptor_ = wire::auth::Cfb8Cipher::create(inboundKey, inboundIv);
        encryptor_ = wire::auth::Cfb8Cipher::create(outboundKey, outboundIv);
        return decryptor_.has_value() && encryptor_.has_value();
    }
    // The holder ciphers for the client, so that the stream outlives this process.
    holder::Keys keys;
    if (inboundKey.size() != keys.inboundKey.size() || inboundIv.size() != keys.inboundIv.size() ||
        outboundKey.size() != keys.outboundKey.size() || outboundIv.size() != keys.outboundIv.size())
        return false;
    std::ranges::copy(inboundKey, keys.inboundKey.begin());
    std::ranges::copy(inboundIv, keys.inboundIv.begin());
    std::ranges::copy(outboundKey, keys.outboundKey.begin());
    std::ranges::copy(outboundIv, keys.outboundIv.begin());
    return queue(holder::encodeKeys(keys));
}

bool ClientSession::resume(std::span<const std::uint8_t> blob) {
    wire::io::ByteBuffer in;
    in.writeBytes(blob);
    if (in.readByte() != kResumeLayout)
        return false;
    wire::auth::SessionProfile profile;
    profile.name = wire::protocol::readString(in, kMaxText);
    profile.id = wire::protocol::readUuid(in);
    const auto properties = std::clamp(wire::protocol::varInt::read(in), 0, kMaxProperties);
    for (std::int32_t index = 0; index < properties; ++index) {
        wire::auth::SessionProfileProperty property;
        property.name = wire::protocol::readString(in, kMaxText);
        property.value = wire::protocol::readString(in, kMaxText);
        const bool is_signed = wire::protocol::readBoolean(in);
        auto signature = wire::protocol::readString(in, kMaxText);
        if (is_signed)
            property.signature = std::move(signature);
        profile.properties.push_back(std::move(property));
    }
    virtualHost_ = wire::protocol::readString(in, kMaxText);
    virtualPort_ = static_cast<std::uint16_t>(wire::protocol::varInt::read(in));
    originAddress_ = wire::protocol::readString(in, kMaxText);
    originPort_ = static_cast<std::uint16_t>(wire::protocol::varInt::read(in));
    nativeProtocol_ = wire::protocol::varInt::read(in);
    const auto compression = wire::protocol::varInt::read(in);
    const auto server = wire::protocol::readString(in, kMaxText);
    const auto settings = wire::protocol::varInt::read(in);
    if (in.failed() || settings < 0 || settings > kMaxSettings ||
        in.readableBytes() != static_cast<std::size_t>(settings))
        return false;
    clientSettings_.writeBytes(in.readable());
    compressionThreshold_ = compression;
    if (compression >= 0)
        compression_ = compression;
    name_ = profile.name;
    profile_ = std::move(profile);
    resumed_ = true;
    state_ = State::kBackendLogin;
    loginDeadline_ = Clock::now() + std::chrono::milliseconds{settings_.loginTimeoutMs};
    readDeadline_ = loginDeadline_;
    targets_ = routes_->select(virtualHost_);
    for (std::size_t index = 0; index < backends_->size(); ++index)
        if ((*backends_)[index].name == server) {
            requestedTarget_ = {index};
            targets_ = requestedTarget_;
        }
    if (playerLogin_)
        if (const auto turnedAway = playerLogin_(profile_->name, profile_->id.toString(), clientAddress()))
            return refuseMiniMessage(*turnedAway);
    return route();
}

} // namespace basalt::proxy::runtime::detail
