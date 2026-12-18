#include "RouteVersions.hpp"

#include <basalt/proxy/runtime/BuildInfo.hpp>
#include <basalt/wire/multiversion/ProtocolVersions.hpp>

#include <algorithm>
#include <array>

namespace basalt::proxy::runtime::detail {

bool translatedClientVerified(std::int32_t protocol) noexcept {
    namespace versions = wire::multiversion::protocolVersions;
    constexpr std::array<std::int32_t, 50> kVerified = {108,
                                                        110,
                                                        210,
                                                        316,
                                                        485,
                                                        754,
                                                        757,
                                                        760,
                                                        763,
                                                        765,
                                                        766,
                                                        768,
                                                        772,
                                                        773,

                                                        versions::kV1_8,
                                                        versions::kV1_9,
                                                        versions::kV1_9_2,
                                                        versions::kV1_11,
                                                        versions::kV1_12,
                                                        versions::kV1_12_1,
                                                        versions::kV1_12_2,
                                                        versions::kV1_13,
                                                        versions::kV1_13_1,
                                                        versions::kV1_13_2,
                                                        versions::kV1_14,
                                                        versions::kV1_14_1,
                                                        versions::kV1_14_3,
                                                        versions::kV1_14_4,
                                                        versions::kV1_15,
                                                        versions::kV1_15_1,
                                                        versions::kV1_15_2,
                                                        versions::kV1_16,
                                                        versions::kV1_16_1,
                                                        versions::kV1_16_2,
                                                        versions::kV1_16_3,
                                                        versions::kV1_17,
                                                        versions::kV1_17_1,
                                                        versions::kV1_18_2,
                                                        versions::kV1_19,
                                                        versions::kV1_19_3,
                                                        versions::kV1_19_4,
                                                        versions::kV1_20_2,
                                                        versions::kV1_21,
                                                        versions::kV1_21_4,
                                                        versions::kV1_21_5,
                                                        versions::kV1_21_6,
                                                        versions::kV1_21_11,
                                                        versions::kV26_1,
                                                        versions::kV26_2,
                                                        versions::kV26_3};
    return std::ranges::find(kVerified, protocol) != kVerified.end();
}

bool backendVerified(std::int32_t protocol) noexcept {
    constexpr std::array<std::int32_t, 50> kVerified = {107, 108, 109, 315, 477, 735, 47,  110, 210, 316, 335, 338, 340,
                                                        393, 401, 404, 480, 485, 490, 498, 573, 575, 578, 736, 764, 751,
                                                        753, 754, 755, 756, 757, 758, 759, 760, 761, 762, 763, 765, 766,
                                                        767, 768, 769, 770, 771, 772, 773, 774, 775, 776, 777};
    return std::ranges::find(kVerified, protocol) != kVerified.end();
}

bool upwardVerified(std::int32_t protocol) noexcept {
    namespace versions = wire::multiversion::protocolVersions;
    return protocol == versions::kV26_3 || protocol == versions::kV26_2 || protocol == versions::kV26_1 ||
           protocol == versions::kV1_21_11 || protocol == versions::kV1_21_9 || protocol == versions::kV1_21_7 ||
           protocol == versions::kV1_21_6 || protocol == versions::kV1_21_5 || protocol == versions::kV1_21_4 ||
           protocol == versions::kV1_21_2 || protocol == versions::kV1_21 || protocol == versions::kV1_20_5 ||
           protocol == versions::kV1_20_3 || protocol == versions::kV1_20_2 || protocol == versions::kV1_20 ||
           protocol == versions::kV1_19_4 || protocol == versions::kV1_19_3 || protocol == versions::kV1_19_1 ||
           protocol == versions::kV1_19 || protocol == versions::kV1_18_2 || protocol == versions::kV1_18 ||
           protocol == versions::kV1_17_1 || protocol == versions::kV1_17 || protocol == versions::kV1_16_4 ||
           protocol == versions::kV1_16_3 || protocol == versions::kV1_16_2 || protocol == versions::kV1_16_1 ||
           protocol == versions::kV1_16 || protocol == versions::kV1_15_2 || protocol == versions::kV1_15_1 ||
           protocol == versions::kV1_15 || protocol == versions::kV1_14_4 || protocol == versions::kV1_14_3 ||
           protocol == versions::kV1_14_2 || protocol == versions::kV1_14_1 || protocol == versions::kV1_14 ||
           protocol == versions::kV1_13_2 || protocol == versions::kV1_13_1 || protocol == versions::kV1_13 ||
           protocol == versions::kV1_12_2 || protocol == versions::kV1_12_1 || protocol == versions::kV1_12 ||
           protocol == versions::kV1_11_1 || protocol == versions::kV1_11 || protocol == versions::kV1_10 ||
           protocol == versions::kV1_9_4 || protocol == versions::kV1_9_2 || protocol == versions::kV1_9_1 ||
           protocol == versions::kV1_9 || protocol == versions::kV1_8;
}

LoginFinishedTail loginFinishedTail(std::int32_t protocol) noexcept {
    namespace versions = wire::multiversion::protocolVersions;
    if (protocol > versions::kV26_3)
        return LoginFinishedTail::kOptions;
    if (protocol >= versions::kV26_2)
        return LoginFinishedTail::kSessionId;
    return protocol >= versions::kV1_21_2 || protocol < versions::kV1_20_5 ? LoginFinishedTail::kNone
                                                                           : LoginFinishedTail::kStrictErrorsFlag;
}

std::int32_t canonicalProtocol(std::int32_t protocol) noexcept {
    return wire::multiversion::protocolVersions::isNativeShape(protocol) ? buildInfo::kProtocolVersion : protocol;
}

std::int32_t effectiveProtocol(std::int32_t configured, std::int32_t clientProtocol) noexcept {
    if (configured != 0)
        return configured;
    return clientProtocol != 0 ? clientProtocol : buildInfo::kProtocolVersion;
}

std::expected<void, RouteRefusal> resolveRoute(std::int32_t clientProtocol, std::int32_t backendProtocol) noexcept {
    constexpr std::int32_t kNative = buildInfo::kProtocolVersion;
    clientProtocol = canonicalProtocol(clientProtocol);
    backendProtocol = canonicalProtocol(backendProtocol);
    if (backendProtocol != kNative) {
        if (backendProtocol == clientProtocol && backendVerified(backendProtocol))
            return {};
        if ((clientProtocol == kNative || clientProtocol == 0) && upwardVerified(backendProtocol))
            return {};
        return std::unexpected(clientProtocol == kNative ? RouteRefusal::kBackendUnsupported
                                                         : RouteRefusal::kNoTranslation);
    }
    if (clientProtocol == kNative || translatedClientVerified(clientProtocol))
        return {};
    return std::unexpected(RouteRefusal::kClientUnsupported);
}

} // namespace basalt::proxy::runtime::detail
