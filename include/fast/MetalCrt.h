#pragma once

namespace Fast::MetalCrt {
// Persisted IDs 0–2 belong to the original iPad filter.
enum Preset { Off = 0, Subtle = 1, Strong = 2, EnhancedSubtle = 3, EnhancedStrong = 4 };

inline constexpr char Filter[] = "gEnhancements.Graphics.CrtFilter";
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
} // namespace Fast::MetalCrt
