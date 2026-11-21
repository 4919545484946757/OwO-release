#pragma once

#include "owo/model/model_backend.h"
#include <filesystem>

namespace owo::model {
inline constexpr std::string_view kStanzaBackendId = "owo.stanza.zh-hans.v1";

struct StanzaBackendLoadResult {
    std::unique_ptr<IModelBackend> backend;
    std::string diagnostic;
    [[nodiscard]] explicit operator bool() const noexcept { return backend != nullptr; }
};

[[nodiscard]] StanzaBackendLoadResult load_stanza_backend(
    const std::filesystem::path& python, const std::filesystem::path& worker,
    const std::filesystem::path& models);
} // namespace owo::model
