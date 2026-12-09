#pragma once

#include "BackendAttempts.hpp"
#include "IdRenumbering.hpp"

#include <basalt/wire/auth/Cfb8Cipher.hpp>
#include <basalt/wire/auth/KeyExchange.hpp>
#include <basalt/wire/io/ByteBuffer.hpp>
#include <basalt/wire/io/EventLoop.hpp>
#include <basalt/wire/io/TcpSocket.hpp>
#include <basalt/wire/protocol/EnvelopeEndpoint.hpp>

#include <chrono>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace basalt::proxy::config {
struct BackendConfig;
}

namespace basalt::wire::auth {
struct SessionProfile;
}

namespace basalt::wire::protocol::cookie {
struct ResponsePacket;
}

namespace basalt::wire::protocol::login {
struct LoginFinishedPacket;
}

namespace basalt::proxy::runtime::detail {

class CookieCache;
struct NativeForwarding;

enum class BackendLoginError { kUnsupported, kMalformed, kIo, kLimit };

/// Native backend packet transport; all buffers and calls belong to the session's I/O owner.
class BackendLogin {
public:
    using Clock = std::chrono::steady_clock;
    [[nodiscard]] Clock::time_point deadline(bool readingPaused = false) const;
    void expectWriteUntil(Clock::time_point deadline);
    void expectReadUntil(Clock::time_point deadline);
    void boundPreparation(Clock::time_point deadline);
    void retire();

    enum class CookieAction { kCached, kRequestClient };
    enum class Phase { kUnstarted, kLogin, kLoginAccepted, kConfiguration, kPlay, kRetired };

    [[nodiscard]] Phase phase() const { return phase_; }

    static constexpr std::size_t kCapacity = 1024;
    static constexpr std::size_t kReadCapacity = 16 * 1024;
    static constexpr std::size_t kBytes = 3 * kCapacity;
    static constexpr std::size_t kLoginPacketLimit = 64 * 1024;
    static constexpr std::size_t kForwardingPacketLimit = 128 * 1024;
    static constexpr std::size_t kMaxIdentityFrame = 3 * 1024 * 1024;
    BackendLogin(wire::io::TcpConnection connection, std::pmr::memory_resource& memory, BackendAttempt attempt);

    [[nodiscard]] BackendAttempt attempt() const { return attempt_; }

    void useIds(const IdRenumbering* ids) { ids_ = ids; }

    /// What the signed forwarding says the player came in as: 0 Java, 1 Bedrock, 2 other, and their own id there.
    void useOrigin(std::uint8_t origin, std::string id) {
        origin_ = origin;
        originId_ = std::move(id);
    }

    /// A Bedrock player the backend is asked to serve itself, with the Bedrock protocol of the client; the envelope
    /// opens after login.
    void delegateBedrock(wire::protocol::sessionEnvelope::BedrockIdentity identity, std::int32_t protocol) {
        bedrockIdentity_ = std::move(identity);
        bedrockProtocol_ = protocol;
    }

    /// Logs in on the native protocol and asks the backend, through the envelope, to translate this client protocol.
    void carryClient(std::int32_t protocol) { carried_ = protocol; }

    [[nodiscard]] bool delegated() const { return envelopeActive_; }

    [[nodiscard]] const std::string& disconnectMessage() const { return disconnectMessage_; }

    [[nodiscard]] std::int32_t protocol() const { return protocol_; }

    [[nodiscard]] bool forwarded() const { return forwarded_; }

    void cancelCookieRequest();

    [[nodiscard]] bool hasCookieRequest() const { return cookieKey_.readableBytes() != 0; }

    [[nodiscard]] std::span<const std::uint8_t> pendingCookieKey() const { return cookieKey_.readable(); }

    [[nodiscard]] std::expected<CookieAction, BackendLoginError> requestCookie(wire::io::ByteBuffer& packet,
                                                                               const CookieCache& cache);
    [[nodiscard]] std::expected<void, BackendLoginError> answerCookie(wire::io::ByteBuffer& packet, CookieCache& cache);

    [[nodiscard]] std::expected<void, BackendLoginError>
    answerCookie(const wire::protocol::cookie::ResponsePacket& response, CookieCache& cache);
    /// Caller correlates and validates the response before relay.
    [[nodiscard]] std::expected<void, BackendLoginError>
    relayCookie(const wire::protocol::cookie::ResponsePacket& response);

    /// Configuration, profile and address must remain valid until login acknowledgement or closure.
    [[nodiscard]] std::expected<void, BackendLoginError>
    start(const config::BackendConfig& backend, const wire::auth::SessionProfile& profile, std::string_view virtualHost,
          std::uint16_t virtualPort, std::string_view remoteAddress, std::uint16_t remotePort = 0,
          const NativeForwarding* native = nullptr, std::int32_t protocol = 0);
    /// Query begins after its packet ID. Replies affect only this transport.
    [[nodiscard]] std::expected<void, BackendLoginError> answerPluginQuery(wire::io::ByteBuffer& query);

    /// Returned packet view expires on the next call. No frontend framing/cipher state is shared.
    [[nodiscard]] std::expected<std::span<const std::uint8_t>, BackendLoginError> ready(const wire::io::IoReady& event,
                                                                                        bool read = true);
    [[nodiscard]] std::expected<void, BackendLoginError> queue(std::span<const std::uint8_t> packet,
                                                               std::size_t loginLimit = kCapacity);

    [[nodiscard]] std::int64_t handle() const { return connection_.nativeHandle(); }

    [[nodiscard]] std::uint64_t serial() const noexcept { return serial_; }

    [[nodiscard]] wire::io::IoInterest interest(bool read = true) const;

    [[nodiscard]] std::size_t pendingBytes() const { return output_.readableBytes(); }

    [[nodiscard]] bool hasOutput() const { return output_.readableBytes() != 0; }

    /// Writes what the socket takes now; a failure is left for the next readiness event to report.
    void flushOpportunistically();

    /// Packet begins after its ID. Identity is checked before this transport accepts login.
    [[nodiscard]] std::expected<wire::protocol::login::LoginFinishedPacket, BackendLoginError>
    acceptLogin(wire::io::ByteBuffer& packet);
    [[nodiscard]] bool acknowledgeLogin();
    [[nodiscard]] bool beginConfiguration();
    [[nodiscard]] bool finishConfiguration();

    [[nodiscard]] std::size_t allocated() const;

    [[nodiscard]] bool hasBufferedFrame() const { return bufferedPacket(); }

private:
    [[nodiscard]] bool bufferedPacket() const;
    [[nodiscard]] bool inLogin() const;
    /// 26.4 turns compression and encryption on with a reply, not when it is announced.
    [[nodiscard]] bool defersOptions() const;
    [[nodiscard]] std::expected<void, BackendLoginError> exchangeKey(wire::io::ByteBuffer& packet);
    [[nodiscard]] std::expected<void, BackendLoginError> applyOptions(wire::io::ByteBuffer& packet);
    [[nodiscard]] std::expected<void, BackendLoginError>
    queueCookie(std::string_view key, std::optional<std::span<const std::uint8_t>> payload);
    [[nodiscard]] bool advance(Phase from, Phase to);
    std::pmr::memory_resource& memory_;
    Clock::time_point preparationDeadline_ = Clock::time_point::max();
    Clock::time_point readDeadline_ = Clock::time_point::max();
    Clock::time_point writeDeadline_ = Clock::time_point::max();
    const config::BackendConfig* backendConfig_ = nullptr;
    const wire::auth::SessionProfile* profile_ = nullptr;
    std::string_view remoteAddress_;
    const BackendAttempt attempt_;
    bool forwarded_ = false;
    const NativeForwarding* native_ = nullptr;
    bool envelopeSelected_ = false;
    bool envelopeActive_ = false;
    std::optional<wire::protocol::sessionEnvelope::BedrockIdentity> bedrockIdentity_;
    std::int32_t bedrockProtocol_ = 0;
    std::int32_t carried_ = 0;
    std::string disconnectMessage_;
    std::optional<wire::protocol::sessionEnvelope::EnvelopeEndpoint> envelope_;
    std::uint8_t origin_ = 0;
    std::string originId_;
    std::string_view virtualHost_;
    std::uint16_t virtualPort_ = 0;
    std::uint16_t remotePort_ = 0;
    wire::io::TcpConnection connection_;
    wire::io::ByteBuffer cookieKey_;
    std::uint64_t cookieRevision_ = 0;
    wire::io::ByteBuffer input_;
    wire::io::ByteBuffer output_;
    wire::io::ByteBuffer frame_;
    wire::io::ByteBuffer wrapped_;
    std::uint64_t serial_;
    bool allocationReady_ = false;
    Phase phase_ = Phase::kUnstarted;
    const IdRenumbering* ids_ = nullptr;
    std::int32_t protocol_ = 0;
    bool compressionNegotiated_ = false;
    std::optional<std::int32_t> offeredCompression_;
    std::optional<std::int32_t> compression_;
    std::optional<std::int32_t> outCompression_;
    std::optional<wire::auth::ExchangeResult> sessionKeys_;
    std::optional<wire::auth::Cfb8Cipher> encryptor_;
    std::optional<wire::auth::Cfb8Cipher> decryptor_;
};

} // namespace basalt::proxy::runtime::detail
