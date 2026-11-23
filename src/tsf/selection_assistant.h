#pragma once
#include <Windows.h>
#include <msctf.h>
#include <wrl/client.h>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#ifdef OWO_TSF_TEST_ACCESS
#include <filesystem>
#endif
#include "owo/tsf/input_method_context.h"

namespace owo::tsf {
class TextService;
inline constexpr UINT_PTR kSelectionAssistantTimer = 0x4f574f41;
#ifdef OWO_TSF_TEST_ACCESS
std::filesystem::path test_selection_host_path(const std::filesystem::path& module_path);
std::pair<bool, std::wstring> test_selection_worker(const wchar_t* executable);
#endif
class SelectionAssistant final {
public:
    explicit SelectionAssistant(TextService& service) : service_(service) {}
    ~SelectionAssistant();
    bool active() const noexcept { return active_; }
    bool test(ITfContext*, WPARAM, LPARAM flags = 0);
    bool key(ITfContext*, WPARAM, LPARAM flags = 0);
    void choose(std::size_t);
    void poll();
    void cancel();
    std::wstring header() const;
private:
#ifdef OWO_TSF_TEST_ACCESS
    friend struct SelectionAssistantTestAccess;
#endif
    [[nodiscard]] bool matches_trigger(WPARAM key) const;
    void show();
    void confirm_window();
    void start(std::size_t);
    bool unchanged(bool write, const std::wstring& replacement = {});
    TextService& service_;
    bool active_{}, busy_{}, failed_{};
    bool awaiting_trust_{};
    EditWindowIdentity trust_window_{};
    std::size_t operation_{};
    Microsoft::WRL::ComPtr<ITfContext> context_;
    Microsoft::WRL::ComPtr<ITfRange> range_;
    HWND focus_{};
    WPARAM trigger_key_{};
    std::wstring selection_, surrounding_, application_, error_;
    std::jthread worker_;
    std::mutex mutex_;
    struct Result { bool ok{}; std::wstring text; };
    std::optional<Result> result_;
};
}
