/*
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#include "tier_display_mac.h"

#import <AppKit/AppKit.h>

#include "rd_log.h"

#include <unistd.h>

// The virtual-display classes are private, so they are looked up at runtime: a
// macOS update can then only disable the feature instead of crashing the app.
@interface CDVDDescriptor : NSObject
@property(copy) NSString* name;
@property CGSize sizeInMillimeters;
@property uint32_t maxPixelsWide, maxPixelsHigh, vendorID, productID, serialNum;
@end

@interface CDVDMode : NSObject
- (instancetype)initWithWidth:(NSUInteger)width height:(NSUInteger)height
                  refreshRate:(double)rate;
@end

@interface CDVDSettings : NSObject
@property BOOL hiDPI;
@property(copy) NSArray* modes;
@end

@interface CDVirtualDisplay : NSObject
- (instancetype)initWithDescriptor:(CDVDDescriptor*)descriptor;
- (BOOL)applySettings:(CDVDSettings*)settings;
@property(readonly) CGDirectDisplayID displayID;
@end

namespace crossdesk {
namespace {

constexpr uint32_t kTierVendor = 0x4352;
constexpr uint32_t kTierProduct = 7;
constexpr uint32_t kTierSerial = 99;
// The tallest tier (1920x1264) needs 2528 pixels at 2x.
constexpr uint32_t kTierMaxWidth = 3840;
constexpr uint32_t kTierMaxHeight = 2560;

bool CompleteMirror(CGDirectDisplayID display, CGDirectDisplayID master) {
  CGDisplayConfigRef config = nullptr;
  if (CGBeginDisplayConfiguration(&config) != kCGErrorSuccess) {
    LOG_WARN("Mirror: begin configuration failed");
    return false;
  }
  const CGError mirror =
      CGConfigureDisplayMirrorOfDisplay(config, display, master);
  if (mirror != kCGErrorSuccess) {
    CGCancelDisplayConfiguration(config);
    LOG_WARN("Mirror: configure failed err={} display={} master={}", int(mirror),
             display, master);
    return false;
  }
  const CGError done = CGCompleteDisplayConfiguration(config, kCGConfigureForSession);
  if (done != kCGErrorSuccess) LOG_WARN("Mirror: complete failed err={}", int(done));
  return done == kCGErrorSuccess;
}

}  // namespace

MacTierDisplay& MacTierDisplay::Instance() {
  static MacTierDisplay instance;
  return instance;
}

MacTierDisplay::~MacTierDisplay() { Deactivate(); }

bool MacTierDisplay::CreateVirtual(int width, int height) {
  Class descriptor_class = NSClassFromString(@"CGVirtualDisplayDescriptor");
  Class mode_class = NSClassFromString(@"CGVirtualDisplayMode");
  Class settings_class = NSClassFromString(@"CGVirtualDisplaySettings");
  Class display_class = NSClassFromString(@"CGVirtualDisplay");
  if (!descriptor_class || !mode_class || !settings_class || !display_class)
    return false;

  CDVDDescriptor* descriptor = [[descriptor_class alloc] init];
  descriptor.name = @"CrossDesk Tier Display";
  descriptor.maxPixelsWide = kTierMaxWidth;
  descriptor.maxPixelsHigh = kTierMaxHeight;
  descriptor.sizeInMillimeters = CGSizeMake(509, 286);
  descriptor.vendorID = kTierVendor;
  descriptor.productID = kTierProduct;
  descriptor.serialNum = kTierSerial;

  CDVirtualDisplay* screen =
      [(CDVirtualDisplay*)[display_class alloc] initWithDescriptor:descriptor];
  if (!screen) return false;

  CDVDSettings* settings = [[settings_class alloc] init];
  // Force HiDPI: every tier is rendered at 2x so text stays sharp even when
  // the panel has to scale the mirrored image.
  settings.hiDPI = YES;
  NSMutableArray* modes = [NSMutableArray array];
  NSMutableArray* preferred = [NSMutableArray array];
  for (const auto& tier : kMacHiDpiTiers) {
    for (double refresh : {60.0, 120.0}) {
      CDVDMode* mode = [(CDVDMode*)[mode_class alloc]
          initWithWidth:NSUInteger(tier.width)
                 height:NSUInteger(tier.height)
            refreshRate:refresh];
      if (!mode) continue;
      [modes addObject:mode];
      if (tier.width == width && tier.height == height && refresh == 60.0)
        [preferred addObject:mode];
    }
  }
  if (!modes.count) return false;
  // Apply the requested tier first so the mirrored panel adopts it.
  NSMutableArray* ordered = [NSMutableArray arrayWithArray:preferred];
  for (id mode in modes)
    if (![preferred containsObject:mode]) [ordered addObject:mode];
  settings.modes = ordered;
  if (![screen applySettings:settings]) return false;

  display_ = (void*)CFBridgingRetain(screen);
  tier_id_ = screen.displayID;
  if (tier_id_ == kCGNullDirectDisplay) return false;
  // Mirroring a display that is not online yet fails with a generic CGError,
  // so wait briefly for the virtual output to come up.
  for (int i = 0; i < 40; ++i) {
    if (CGDisplayIsOnline(tier_id_) && CGDisplayIsActive(tier_id_)) break;
    usleep(50 * 1000);
  }
  return true;
}

void MacTierDisplay::ReleaseVirtual() {
  if (display_) {
    CFRelease(display_);
    display_ = nullptr;
  }
  tier_id_ = kCGNullDirectDisplay;
}

bool MacTierDisplay::Activate(CGDirectDisplayID physical,
                              int width,
                              int height) {
  if (physical == kCGNullDirectDisplay || width <= 0 || height <= 0) return false;
  if (active_ && physical_id_ == physical && width_ == width && height_ == height)
    return true;
  if (active_) Deactivate();

  original_mode_ = CGDisplayCopyDisplayMode(physical);
  if (!CreateVirtual(width, height)) {
    if (original_mode_) {
      CGDisplayModeRelease(original_mode_);
      original_mode_ = nullptr;
    }
    LOG_WARN("Tier display creation failed ({}x{})", width, height);
    return false;
  }
  bool mirrored = false;
  for (int attempt = 0; attempt < 4 && !mirrored; ++attempt) {
    mirrored = CompleteMirror(physical, tier_id_);
    if (!mirrored) usleep(80 * 1000);
  }
  if (!mirrored) {
    LOG_WARN("Tier display mirroring failed ({}x{}) physical={} virtual={}", width,
             height, physical, tier_id_);
    ReleaseVirtual();
    if (original_mode_) {
      CGDisplayModeRelease(original_mode_);
      original_mode_ = nullptr;
    }
    return false;
  }
  physical_id_ = physical;
  width_ = width;
  height_ = height;
  active_ = true;
  LOG_INFO("Tier display active: {}x{} mirrored to {} (virtual {})", width,
           height, physical, tier_id_);
  return true;
}

void MacTierDisplay::Deactivate() {
  if (!active_) return;
  const bool unmirsored = CompleteMirror(physical_id_, kCGNullDirectDisplay);
  if (!unmirsored) LOG_WARN("Tier display unmirror failed");
  // The panel can come back on an unrelated mode after unmirroring, so put the
  // exact original mode back.
  if (original_mode_ && physical_id_ != kCGNullDirectDisplay) {
    CGDisplaySetDisplayMode(physical_id_, original_mode_, nullptr);
    CGDisplayModeRelease(original_mode_);
    original_mode_ = nullptr;
  }
  ReleaseVirtual();
  LOG_INFO("Tier display released");
  active_ = false;
  physical_id_ = kCGNullDirectDisplay;
  width_ = 0;
  height_ = 0;
}

}  // namespace crossdesk
