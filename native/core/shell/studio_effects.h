// Windows Studio Effects: what the camera's driver can do to its picture (automatic framing, eye
// contact, the background blurred), read and kept as the camera's defaults (Windows' own store,
// Windows 11 22H2). Reading does not turn the camera on.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace atrium {

enum class StudioEffect { Framing, EyeContact, Background };
inline constexpr size_t kStudioEffects = 3;

// An effect's flags (ksmedia.h's KSCAMERA_EXTENDEDPROP_*); 0 is off.
inline constexpr uint64_t kStudioOn = 1;           // framing; the standard eye contact and blur
inline constexpr uint64_t kStudioTeleprompter = 2; // eye contact while reading
inline constexpr uint64_t kStudioPortrait = 1 | 4; // the blur of a shallow focus

struct StudioState {
    std::wstring camera; // its symbolic link; empty: no camera has effects
    std::array<uint64_t, kStudioEffects> can{}, flags{};
};

// Both may block (worker thread, COM initialised).
StudioState ReadStudioEffects();
bool SetStudioEffect(const std::wstring& camera, StudioEffect effect, uint64_t flags);

} // namespace atrium
