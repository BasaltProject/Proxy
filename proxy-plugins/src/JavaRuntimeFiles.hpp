#pragma once

#include <basalt/proxy/plugins/JavaAdapter.hpp>

#include <expected>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace basalt::proxy::plugins {

/// The classpath of one facade in `folder`, unpacking it and downloading its libraries when they are missing.
[[nodiscard]] std::expected<std::vector<std::string>, std::string>
prepareFacade(const JavaFacade& facade, const std::filesystem::path& folder, const std::string& jarName,
              const std::function<void(std::string_view)>& log);

} // namespace basalt::proxy::plugins
