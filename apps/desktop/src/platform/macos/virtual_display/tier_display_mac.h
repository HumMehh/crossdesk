/*
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _TIER_DISPLAY_MAC_H_
#define _TIER_DISPLAY_MAC_H_

#include <CoreGraphics/CGDirectDisplay.h>

namespace crossdesk {

// Scaling tiers derived from the tablet panel (2800x1840, 1.52 aspect).
// 1400x920 is the only exact 2x step, so it is the sharpest starting point.
struct MacHiDpiTier {
  int width;
  int height;
};

inline constexpr MacHiDpiTier kMacHiDpiTiers[] = {
    {1920, 1264}, {1680, 1104}, {1440, 810},
    {1400, 920},  {1280, 840},  {1120, 736}};
inline constexpr int kMacHiDpiTierCount =
    int(sizeof(kMacHiDpiTiers) / sizeof(kMacHiDpiTiers[0]));

inline bool IsMacHiDpiTier(int width, int height) {
  for (const auto& tier : kMacHiDpiTiers)
    if (tier.width == width && tier.height == height) return true;
  return false;
}

// Physical panels do not expose arbitrary "looks like" sizes, so a tier the
// panel lacks is served by a HiDPI virtual display that the panel mirrors.
// Rendering then happens at the tier's logical size with 2x backing pixels,
// and the panel shows a scaled copy of it.
class MacTierDisplay {
 public:
  static MacTierDisplay& Instance();

  MacTierDisplay(const MacTierDisplay&) = delete;
  MacTierDisplay& operator=(const MacTierDisplay&) = delete;

  // Idempotent for the same request; switches tiers otherwise.
  bool Activate(CGDirectDisplayID physical, int width, int height);
  // Restores the panel's original mode and releases the virtual display.
  void Deactivate();

  bool active() const { return active_; }
  CGDirectDisplayID physical_id() const { return physical_id_; }
  int width() const { return width_; }
  int height() const { return height_; }

 private:
  MacTierDisplay() = default;
  ~MacTierDisplay();

  bool CreateVirtual(int width, int height);
  void ReleaseVirtual();

  void* display_ = nullptr;  // CGVirtualDisplay, retained while active
  CGDirectDisplayID tier_id_ = kCGNullDirectDisplay;
  CGDirectDisplayID physical_id_ = kCGNullDirectDisplay;
  CGDisplayModeRef original_mode_ = nullptr;
  int width_ = 0;
  int height_ = 0;
  bool active_ = false;
};

}  // namespace crossdesk

#endif
