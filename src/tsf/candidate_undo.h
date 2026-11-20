#pragma once

#include "owo/tsf/input_method_context.h"

#include <algorithm>
#include <array>
#include <optional>
#include <string_view>
#include <wrl/client.h>

namespace owo::tsf {

// The application owns Undo. These bounded fingerprints are checked in TSF
// read locks on both sides of the application's command; they never write.
class CandidateUndoEvidence {
#ifdef OWO_TSF_TEST_ACCESS
    friend struct SelectionAssistantTestAccess;
#endif
    using Range = Microsoft::WRL::ComPtr<ITfRange>;
    static constexpr LONG max_span = 1024;
    static constexpr LONG flank = 12;
    struct Fingerprint {
        ULONG length{};
        std::uint64_t hash{14695981039346656037ULL};
        bool operator==(const Fingerprint&) const = default;
    };
    Range start_;
    EditWindowIdentity window_;
    Fingerprint previous_, committed_, left_, right_;
    std::optional<LONG> offset_, committed_document_end_;
    bool selection_proof_{};

    static Fingerprint digest(std::wstring_view value) {
        Fingerprint result{static_cast<ULONG>(value.size())};
        for (const auto unit : value)
            result.hash = (result.hash ^ static_cast<std::uint16_t>(unit)) * 1099511628211ULL;
        return result;
    }
    static std::optional<Fingerprint> read(ITfRange* range, TfEditCookie cookie, LONG limit) {
        std::array<wchar_t, max_span + 1> buffer{};
        ULONG count{};
        if (FAILED(range->GetText(cookie, 0, buffer.data(), static_cast<ULONG>(limit+1), &count)) ||
            count > static_cast<ULONG>(limit)) return {};
        return digest({buffer.data(), count});
    }
    struct Extent { LONG offset{}, length{}; };
    static std::optional<Extent> extent(ITfRange* range) {
        Microsoft::WRL::ComPtr<ITfRangeACP> acp;
        Extent value;
        if (FAILED(range->QueryInterface(IID_PPV_ARGS(&acp))) ||
            FAILED(acp->GetExtent(&value.offset, &value.length)) ||
            value.offset < 0 || value.length < 0) return {};
        return value;
    }
    static std::optional<LONG> position(ITfRange* range) {
        if (const auto value = extent(range)) return value->offset;
        return {};
    }
    static std::optional<LONG> document_end(ITfContext* context, TfEditCookie cookie) {
        Range end;
        if (FAILED(context->GetEnd(cookie, &end)) || !end) return {};
        return position(end.Get());
    }
    static std::optional<Fingerprint> side(ITfRange* range, TfEditCookie cookie, bool before,
                                           std::optional<LONG> available = {}) {
        Range part;
        LONG moved{};
        if (FAILED(range->Clone(&part)) ||
            FAILED(part->Collapse(cookie, before ? TF_ANCHOR_START : TF_ANCHOR_END))) return {};
        const auto distance = available ? (std::min)(flank, *available) : flank;
        const auto shifted = distance == 0 || (before
            ? SUCCEEDED(part->ShiftStart(cookie, -distance, &moved, nullptr))
            : SUCCEEDED(part->ShiftEnd(cookie, distance, &moved, nullptr)));
        if (!shifted || (available && moved != (before ? -distance : distance))) return {};
        const auto result = read(part.Get(), cookie, distance);
        if (available && (!result || result->length != static_cast<ULONG>(distance))) return {};
        return result;
    }
    Range span(TfEditCookie cookie, ULONG length) const {
        Range range;
        LONG moved{};
        if (!start_ || FAILED(start_->Clone(&range)) || FAILED(range->Collapse(cookie, TF_ANCHOR_START)) ||
            (length && (FAILED(range->ShiftEnd(cookie, static_cast<LONG>(length), &moved, nullptr)) ||
                        moved != static_cast<LONG>(length)))) return {};
        return range;
    }
    static bool matches(ITfRange* a, TfEditCookie cookie, TfAnchor edge, ITfRange* b, TfAnchor b_edge) {
        LONG compare{};
        const auto status = edge == TF_ANCHOR_START ? a->CompareStart(cookie, b, b_edge, &compare)
                                                   : a->CompareEnd(cookie, b, b_edge, &compare);
        return SUCCEEDED(status) && compare == 0;
    }
public:
    static std::optional<CandidateUndoEvidence> capture(
        ITfContext* context, ITfRange* replaced, TfEditCookie cookie, std::wstring_view committed,
        const InputContextResolution& resolution, bool inline_preedit) {
        if (!resolution.ordinary_input || !resolution.focus || !resolution.view ||
            committed.empty() || committed.size() > max_span) return {};
        CandidateUndoEvidence proof;
        const auto previous = inline_preedit ? std::optional{Fingerprint{}} : read(replaced, cookie, max_span);
        if (!previous) return {};
        const auto original = extent(replaced);
        const auto original_end = original ? document_end(context, cookie) : std::nullopt;
        std::optional<LONG> before, after;
        // A renderer may recreate its range objects or publish a new cached
        // text snapshot. Calculate the committed size from the pre-write
        // selection; don't depend on the in-flight write snapshot.
        if (original && original_end && original->offset <= *original_end &&
            original->length <= *original_end - original->offset &&
            (inline_preedit || original->length == static_cast<LONG>(previous->length))) {
            const auto expected = static_cast<std::int64_t>(*original_end) - original->length +
                static_cast<LONG>(committed.size());
            if (expected <= MAXLONG) {
                before = original->offset;
                after = *original_end - original->offset - original->length;
                proof.offset_ = before;
                proof.committed_document_end_ = static_cast<LONG>(expected);
                proof.selection_proof_ = true;
            }
        }
        const auto left = side(replaced, cookie, true, before);
        const auto right = side(replaced, cookie, false, after);
        if (!left || !right) return {};
        if (FAILED(replaced->Clone(&proof.start_)) ||
            FAILED(proof.start_->Collapse(cookie, TF_ANCHOR_START)) ||
            FAILED(proof.start_->SetGravity(cookie, TF_GRAVITY_BACKWARD, TF_GRAVITY_BACKWARD)))
            proof.start_.Reset();
        if (!proof.selection_proof_) {
            if (!proof.start_) return {};
            proof.offset_ = position(proof.start_.Get());
        }
        proof.window_ = edit_window_identity(resolution);
        proof.previous_ = *previous;
        proof.committed_ = digest(committed);
        proof.left_ = *left;
        proof.right_ = *right;
        return proof;
    }
    void finish(ITfContext* context, TfEditCookie cookie) {
        if (!selection_proof_) committed_document_end_ = document_end(context, cookie);
    }
    bool matches_document(ITfContext* context, TfEditCookie cookie, bool undone) const {
        const auto resolution = resolve_input_context(context, cookie);
        if (!resolution.ordinary_input || window_ != edit_window_identity(resolution)) return false;
        const auto& fingerprint = undone ? previous_ : committed_;
        std::optional<LONG> end;
        if (committed_document_end_) {
            const auto expected = static_cast<std::int64_t>(*committed_document_end_) +
                static_cast<LONG>(fingerprint.length) - static_cast<LONG>(committed_.length);
            end = document_end(context, cookie);
            if (!end || *end != expected) return false;
        }
        TF_SELECTION current{};
        ULONG count{};
        const auto result = context->GetSelection(cookie, TF_DEFAULT_SELECTION, 1, &current, &count);
        Range selection;
        selection.Attach(current.range);
        if (FAILED(result) || count != 1 || !selection || current.style.fInterimChar) return false;
        if (selection_proof_) {
            const auto live = extent(selection.Get());
            const auto length = static_cast<LONG>(fingerprint.length);
            if (!live || !offset_ || !end || *offset_ > *end || length > *end - *offset_ ||
                live->offset != *offset_ + (undone ? 0 : length) ||
                live->length != (undone ? length : 0)) return false;
            Range range;
            LONG moved{};
            if (FAILED(selection->Clone(&range)) || (!undone && length != 0 &&
                (FAILED(range->ShiftStart(cookie, -length, &moved, nullptr)) || moved != -length))) return false;
            return read(range.Get(), cookie, length) == fingerprint &&
                side(range.Get(), cookie, true, *offset_) == left_ &&
                side(range.Get(), cookie, false, *end - *offset_ - length) == right_;
        }
        if (!start_ || (offset_ && position(start_.Get()) != offset_)) return false;
        const auto range = span(cookie, fingerprint.length);
        if (!range || read(range.Get(), cookie, static_cast<LONG>(fingerprint.length)) != fingerprint ||
            side(range.Get(), cookie, true) != left_ || side(range.Get(), cookie, false) != right_) return false;
        // If Undo restores an originally selected span, require the application
        // to select it again; otherwise re-choosing would insert a duplicate.
        return matches(selection.Get(), cookie, TF_ANCHOR_START, range.Get(), undone ? TF_ANCHOR_START : TF_ANCHOR_END) &&
            matches(selection.Get(), cookie, TF_ANCHOR_END, range.Get(), TF_ANCHOR_END);
    }
};
} // namespace owo::tsf
