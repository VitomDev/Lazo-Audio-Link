#pragma once

#include "core/settings.h"

#include <functional>
#include <optional>
#include <string>

namespace lazo {

// Mutes the output being listened to and gives it back exactly as it was.
// An output that is away when it should be given back stays in
// Settings::pendingUnmutes, also across restarts, until it returns. A mute or
// unmute made by the user is never undone. The output's switch is reached
// through two functions, so this can be tested without audio devices.
class MuteKeeper {
public:
    // The mute of exactly that output; nothing while it is away.
    using GetMuted = std::function<std::optional<bool>(const std::wstring& id)>;
    using SetMuted = std::function<bool(const std::wstring& id, bool muted)>;

    MuteKeeper(GetMuted get, SetMuted set) : get_(std::move(get)), set_(std::move(set)) {}

    // Mutes `wanted` (empty: none right now), gives back any other output
    // Lazo muted and retries the pending ones. Cheap enough to call on a
    // timer. True when `settings` changed and must be saved.
    bool Update(Settings& settings, const std::wstring& wanted);
    // Nobody listens any more: gives everything back.
    bool Stop(Settings& settings);

private:
    GetMuted get_;
    SetMuted set_;
    // This one's switch is the user's while listening: they turned the sound
    // back on, or had it muted already and may turn it on.
    std::wstring released_;
};

}  // namespace lazo
