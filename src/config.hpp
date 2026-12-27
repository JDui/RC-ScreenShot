#pragma once

#include "common.hpp"

namespace rc {

// Returns the per-user folder used for automatic screenshot output.  Keeping
// this in one place makes the default identical for a fresh install, a
// migrated config, and the exporter fallback path.
std::filesystem::path DefaultOutputDirectory();

struct ColorSetting {
  uint32_t rgba = 0xFF3B30FF;  // RRGGBBAA
};

struct HotkeySetting {
  UINT modifiers = MOD_CONTROL | MOD_NOREPEAT;
  UINT virtualKey = VK_OEM_5;
  bool enabled = true;
};

struct StrokeSetting {
  ColorSetting color{};
  float width = 4.0f;
  float opacity = 1.0f;
};

struct ShapeSetting {
  StrokeSetting stroke{};
  ColorSetting fill{0x00000000};
  float fillOpacity = 0.0f;
  float cornerRadius = 0.0f;
};

enum class ArrowKind { Filled, Open, Dashed, Curve, DashedCurve };

struct ArrowOptions {
  ArrowKind kind = ArrowKind::Filled;
  float curvature = 0.45f;
  bool Curved() const { return kind == ArrowKind::Curve || kind == ArrowKind::DashedCurve; }
};

const wchar_t* AppTypeface();

struct TextSetting {
  ColorSetting color{0xFFFFFFFF};
  float size = 28.0f;
  float opacity = 1.0f;
  bool vertical = false;
  bool outline = true;
  float outlineWidth = 2.0f;
};

enum class DefaultAction { Copy, Save };
enum class MosaicStyle { Pixel, Blur, Cover };

struct AppConfig {
  int schemaVersion = 4;
  std::vector<HotkeySetting> hotkeys{
      {},
      {MOD_ALT | MOD_NOREPEAT, VK_OEM_5, true},
  };
  // The first configured hotkey is the regular one-shot capture. The optional
  // second hotkey starts a burst using these values.
  int burstCount = 6;
  float burstIntervalSeconds = 0.08f;
  bool launchAtLogin = false;
  bool silentAtLogin = true;

  std::wstring outputDirectory = DefaultOutputDirectory().wstring();
  std::wstring filenameTemplate = L"RC_yyyyMMdd_HHmmss_fff.jpg";
  int jpegQuality = 80;
  DefaultAction defaultAction = DefaultAction::Copy;
  bool autoSaveOnCopy = false;

  StrokeSetting pen{};
  float penStabilization = 0.35f;
  ShapeSetting rectangle{};
  ShapeSetting ellipse{};
  StrokeSetting line{};
  float lineDensity = 1.0f;  // 0 = widely spaced dashes, 1 = solid
  StrokeSetting arrow{};
  ArrowOptions arrowOptions{};
  TextSetting text{};
  StrokeSetting frame{};
  bool frameEnabled = false;
  bool quickCancel = false;
  MosaicStyle mosaicStyle = MosaicStyle::Pixel;
  float mosaicBrushSize = 32.0f;
  int mosaicPixelSize = 16;
  float mosaicBlurRadius = 6.0f;
  // Rectangle mosaic soft-edge width in pixels. -1 means "auto": follow the
  // current strength (pixel block / blur radius); 0 is a hard edge.
  float mosaicFeather = -1.0f;

  // Relative scroll-capture step interval.  1.0 is the historical default;
  // 0.5 is half as fast (longer wait between capture+stitch steps), which is
  // the recommended starting point because gentler pacing lines up better
  // with smooth-scroll animations and avoids "overshoot" on long pages.
  float scrollSpeed = 0.5f;
  std::wstring language = L"zh-CN";
  std::wstring theme = L"dark";
  std::wstring toolbarPosition = L"auto";
};

class ConfigStore {
 public:
  explicit ConfigStore(std::filesystem::path executablePath);

  const std::filesystem::path& path() const { return path_; }
  const std::filesystem::path& executable_directory() const { return executableDirectory_; }
  AppConfig Load(std::wstring* warning = nullptr) const;
  bool Save(const AppConfig& config, std::wstring* error = nullptr) const;
  std::filesystem::path ResolveOutputDirectory(const AppConfig& config) const;

 private:
  std::filesystem::path executableDirectory_;
  std::filesystem::path path_;
};

bool IsSymbolKey(UINT vk);
std::wstring FormatHotkey(const HotkeySetting& hotkey);
bool ParseHotkeyText(std::wstring_view text, HotkeySetting& out);

}  // namespace rc
