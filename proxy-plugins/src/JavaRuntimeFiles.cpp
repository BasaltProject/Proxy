#include "JavaRuntimeFiles.hpp"

#include <basalt/wire/auth/HttpsClient.hpp>
#include <basalt/wire/common/hash/Sha256.hpp>
#include <basalt/wire/io/FileIO.hpp>

#include <algorithm>
#include <format>
#include <optional>
#include <set>

namespace basalt::proxy::plugins {
namespace {
namespace fs = std::filesystem;

constexpr std::size_t kMaxLibraryBytes = 32UL * 1024UL * 1024UL;

struct Library {
    std::string fileName;
    std::string url;
    std::string sha256;
};

std::vector<Library> parseLibraries(std::string_view text) {
    std::vector<Library> libraries;
    while (!text.empty()) {
        const auto end = std::min(text.find('\n'), text.size());
        std::string_view line = text.substr(0, end);
        text.remove_prefix(std::min(end + 1, text.size()));
        std::vector<std::string> parts;
        while (true) {
            const auto colon = line.find(':');
            parts.emplace_back(line.substr(0, colon));
            if (colon == std::string_view::npos)
                break;
            line.remove_prefix(colon + 1);
        }
        if (parts.size() != 4)
            continue;
        const std::string &group = parts[0], &artifact = parts[1], &version = parts[2];
        const std::string_view repository = group == "com.mojang" ? "https://libraries.minecraft.net"
                                            : group == "com.velocitypowered"
                                                ? "https://repo.papermc.io/repository/maven-public"
                                                : "https://repo1.maven.org/maven2";
        std::string path = group;
        std::ranges::replace(path, '.', '/');
        const std::string fileName = artifact + "-" + version + ".jar";
        libraries.push_back(
            {fileName, std::format("{}/{}/{}/{}/{}", repository, path, artifact, version, fileName), parts[3]});
    }
    return libraries;
}

std::string hexSha256(std::span<const std::uint8_t> bytes) {
    std::string hex;
    for (const auto byte : wire::common::sha256(bytes))
        hex += std::format("{:02x}", byte);
    return hex;
}

std::optional<std::string> place(std::span<const std::uint8_t> bytes, const fs::path& target) {
    const fs::path partial = fs::path{target}.concat(".part");
    std::error_code error;
    if (wire::io::fileIO::writeBytes(partial.string(), bytes))
        fs::rename(partial, target, error);
    else
        error = std::make_error_code(std::errc::io_error);
    return error ? std::optional{"could not write " + target.string()} : std::nullopt;
}

std::optional<std::string> download(const Library& library, const fs::path& target) {
    const auto response = wire::auth::httpsGet(library.url, kMaxLibraryBytes);
    if (!response || !response->ok())
        return "could not download " + library.url + "; check the network connection and start the proxy again";
    if (hexSha256(response->body) != library.sha256)
        return "the SHA-256 of " + library.url + " is not the expected one";
    return place(response->body, target);
}
} // namespace

std::expected<std::vector<std::string>, std::string> prepareFacade(const JavaFacade& facade, const fs::path& folder,
                                                                   const std::string& jarName,
                                                                   const std::function<void(std::string_view)>& log) {
    const fs::path jar = folder / jarName;
    const fs::path cache = folder / "lib";
    std::error_code error;
    std::vector<std::string> classpath{jar.string()};
    if (!facade.jar.empty()) {
        fs::create_directories(cache, error);
        const auto present = wire::io::fileIO::readBytes(jar.string());
        if (!present || !std::ranges::equal(*present, facade.jar))
            if (auto failure = place(facade.jar, jar))
                return std::unexpected(std::move(*failure));
        const auto libraries = parseLibraries(facade.libraries);
        const auto missing = std::ranges::count_if(
            libraries, [&](const Library& library) { return !fs::exists(cache / library.fileName, error); });
        if (missing > 0)
            log(std::format("Downloading {} libraries (once)...", missing));
        for (const Library& library : libraries) {
            const fs::path target = cache / library.fileName;
            if (!fs::exists(target, error))
                if (auto failure = download(library, target))
                    return std::unexpected(std::move(*failure));
            classpath.push_back(target.string());
        }
    } else if (!fs::exists(jar, error)) {
        return std::unexpected(jar.string() + " is missing, and this build of the proxy does not carry it");
    }
    // Libraries the operator added for a plugin come after the ones the facade was built with
    std::set<std::string> extra;
    for (const auto& entry : fs::directory_iterator{cache, error})
        if (entry.path().extension() == ".jar" && !std::ranges::contains(classpath, entry.path().string()))
            extra.insert(entry.path().string());
    classpath.insert(classpath.end(), extra.begin(), extra.end());
    return classpath;
}

} // namespace basalt::proxy::plugins
