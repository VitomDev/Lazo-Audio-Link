#include "core/mute.h"

#include <algorithm>

namespace lazo {

namespace {

// Outputs that never come back must not pile up.
constexpr size_t kMaxPending = 16;

}  // namespace

bool MuteKeeper::Update(Settings& settings, const std::wstring& wanted) {
    std::wstring& muted = settings.mutedOutputId;
    std::vector<std::wstring>& pending = settings.pendingUnmutes;
    const std::wstring mutedBefore = muted;
    const std::vector<std::wstring> pendingBefore = pending;
    const auto changed = [&] { return muted != mutedBefore || pending != pendingBefore; };

    if (!muted.empty() && muted == wanted) {
        // Still muted by Lazo, unless the user turned the sound back on.
        if (get_(muted) == false) {
            released_ = muted;
            muted.clear();
        }
    } else if (!muted.empty()) {
        if (std::find(pending.begin(), pending.end(), muted) == pending.end()) pending.push_back(muted);
        if (pending.size() > kMaxPending) pending.erase(pending.begin());
        muted.clear();
    }

    std::erase_if(pending, [&](const std::wstring& id) {
        if (id == wanted) return false;  // Decided below.
        const auto state = get_(id);
        if (!state) return false;               // Away: when it returns.
        return !*state || set_(id, false);      // Already unmuted, or unmuted now.
    });

    if (wanted.empty() || wanted == muted) return changed();
    if (wanted == released_) return changed();
    released_.clear();
    const auto state = get_(wanted);
    if (!state) return changed();
    const bool ours = std::erase(pending, wanted) > 0;
    if (*state && !ours) {
        released_ = wanted;  // Muted by the user, who keeps it.
    } else if (*state || set_(wanted, true)) {
        muted = wanted;  // By Lazo: now, or before it went away.
    }
    return changed();
}

bool MuteKeeper::Stop(Settings& settings) {
    released_.clear();
    return Update(settings, {});
}

}  // namespace lazo
