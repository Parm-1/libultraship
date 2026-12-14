#pragma once

#include "ship/config/ConsoleVariable.h"

namespace Fast::MetalCrt {
// Enhanced IDs are UI choices only. Build 9 accepts exactly 0–2 in CrtFilter.
enum Preset { Off = 0, Subtle = 1, Strong = 2, EnhancedSubtle = 3, EnhancedStrong = 4 };

inline constexpr char Filter[] = "gEnhancements.Graphics.CrtFilter";
inline constexpr char Enhanced[] = "gEnhancements.Graphics.Crt.Enhanced";
inline constexpr char Bloom[] = "gEnhancements.Graphics.Crt.Bloom";
inline constexpr char Halation[] = "gEnhancements.Graphics.Crt.Halation";
inline constexpr char Beam[] = "gEnhancements.Graphics.Crt.Beam";
inline constexpr char Mask[] = "gEnhancements.Graphics.Crt.Mask";
inline constexpr char Color[] = "gEnhancements.Graphics.Crt.Color";
inline constexpr char Deconvergence[] = "gEnhancements.Graphics.Crt.Deconvergence";
inline constexpr char Curvature[] = "gEnhancements.Graphics.Crt.Curvature";

inline bool IsEnhanced(int preset) {
    return preset == EnhancedSubtle || preset == EnhancedStrong;
}

inline Preset GetPreset(Ship::ConsoleVariable& settings) {
    switch (settings.GetInteger(Filter, Off)) {
        case Subtle:
            return settings.GetInteger(Enhanced, 0) ? EnhancedSubtle : Subtle;
        case Strong:
            return settings.GetInteger(Enhanced, 0) ? EnhancedStrong : Strong;
        default:
            return Off;
    }
}

inline void SetPreset(Ship::ConsoleVariable& settings, int preset) {
    const bool subtle = preset == Subtle || preset == EnhancedSubtle;
    const bool strong = preset == Strong || preset == EnhancedStrong;
    settings.SetInteger(Filter, subtle ? Subtle : strong ? Strong : Off);
    settings.SetInteger(Enhanced, IsEnhanced(preset));
}
} // namespace Fast::MetalCrt
