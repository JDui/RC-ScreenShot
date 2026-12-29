#include "capture.hpp"
#include "config.hpp"
#include "editor.hpp"
#include "annotation.hpp"
#include "exporter.hpp"
#include "stitch.hpp"
#include "subtitle.hpp"
#include "unit_detector.hpp"
#include "uia_detector.hpp"

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <wincodec.h>

namespace {

int failures = 0;

#define CHECK(condition) do { if (!(condition)) { \
  std::cerr << __FILE__ << ':' << __LINE__ << " CHECK failed: " #condition "\n"; ++failures; \
} } while (false)

void TestHdrWhiteLevelAndHighlights() {
  // A desktop gray must retain its sRGB code value regardless of the Windows
  // SDR brightness slider (80 to 480 nits). Previously the midtone boost and
  // a fixed white level washed it out as the slider increased.
  const float grayLinear = std::pow((128.0f / 255.0f + 0.055f) / 1.055f, 2.4f);
  for (float white : {80.0f, 160.0f, 203.0f, 320.0f, 480.0f}) {
    const float gray = grayLinear * white / 203.0f;
    const auto mapped = rc::HdrToSdr(gray, gray, gray, white, 1000.0f);
    for (float channel : mapped) CHECK(std::abs(channel * 255.0f - 128.0f) < 0.01f);
    const auto black = rc::HdrToSdr(0, 0, 0, white, 1000.0f);
    CHECK(black[0] == 0.0f && black[1] == 0.0f && black[2] == 0.0f);
    const auto paper = rc::HdrToSdr(white / 203.0f, white / 203.0f, white / 203.0f,
                                   white, 1000.0f);
    const auto highlight = rc::HdrToSdr(700.0f / 203.0f, 700.0f / 203.0f, 700.0f / 203.0f,
                                       white, 1000.0f);
    CHECK(paper[0] > 0.9f && paper[0] < highlight[0]);
    CHECK(highlight[0] < 1.0f);
    float previous = 0.0f;
    for (int nits = 0; nits <= 1000; ++nits) {
      const float value = nits / 203.0f;
      const auto ramp = rc::HdrToSdr(value, value, value, white, 1000.0f);
      CHECK(std::isfinite(ramp[0]) && ramp[0] >= previous && ramp[0] <= 1.0f);
      previous = ramp[0];
    }
  }
  // Bright saturated colors retain channel ratios in linear light instead of
  // clipping individual channels to white.
  const auto color = rc::HdrToSdr(3.0f, 1.5f, 0.0f, 203.0f, 1000.0f);
  const auto linear = [](float value) { return std::pow((value + 0.055f) / 1.055f, 2.4f); };
  CHECK(color[0] < 1.0f && color[0] > color[1] && color[2] == 0.0f);
  CHECK(std::abs(linear(color[0]) / linear(color[1]) - 2.0f) < 0.0001f);
  CHECK(rc::HdrToSdr(-1, -1, -1, 203, 1000)[0] == 0.0f);
  CHECK(rc::HdrToSdr(0.2f, 0.2f, 0.2f, 0, 0) ==
        rc::HdrToSdr(0.2f, 0.2f, 0.2f, 203, 1000));
}

bool LoadBgra(const std::filesystem::path& path, std::vector<uint8_t>& pixels,
              int& width, int& height) {
  rc::ComPtr<IWICImagingFactory> factory;
  if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                              IID_PPV_ARGS(&factory)))) return false;
  rc::ComPtr<IWICBitmapDecoder> decoder;
  if (FAILED(factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                                WICDecodeMetadataCacheOnLoad, &decoder))) return false;
  rc::ComPtr<IWICBitmapFrameDecode> frame;
  if (FAILED(decoder->GetFrame(0, &frame))) return false;
  rc::ComPtr<IWICFormatConverter> converter;
  if (FAILED(factory->CreateFormatConverter(&converter)) ||
      FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA,
                                   WICBitmapDitherTypeNone, nullptr, 0,
                                   WICBitmapPaletteTypeCustom))) return false;
  UINT imageWidth = 0, imageHeight = 0;
  if (FAILED(converter->GetSize(&imageWidth, &imageHeight))) return false;
  width = static_cast<int>(imageWidth); height = static_cast<int>(imageHeight);
  pixels.resize(static_cast<size_t>(width * height * 4));
  return SUCCEEDED(converter->CopyPixels(nullptr, static_cast<UINT>(width * 4),
                                         static_cast<UINT>(pixels.size()), pixels.data()));
}

void TestHotkeys() {
  const rc::AppConfig defaults;
  CHECK(defaults.hotkeys.size() == 2);
  CHECK(!defaults.quickCancel);
  CHECK(rc::FormatHotkey(defaults.hotkeys[0]) == L"Ctrl+\\");
  CHECK(rc::FormatHotkey(defaults.hotkeys[1]) == L"Alt+\\");
  rc::HotkeySetting key;
  CHECK(rc::ParseHotkeyText(L"Ctrl+\\", key));
  CHECK((key.modifiers & MOD_CONTROL) != 0);
  CHECK(key.virtualKey == VK_OEM_5);
  CHECK(rc::FormatHotkey(key) == L"Ctrl+\\");
  CHECK(rc::ParseHotkeyText(L"Ctrl+Shift+A", key));
  CHECK(key.virtualKey == 'A');
  CHECK(!rc::ParseHotkeyText(L"JustSomeKey", key));
  CHECK(!rc::ParseHotkeyText(L"Ctrl+", key));
  CHECK(!rc::ParseHotkeyText(L"Ctrl", key));
  CHECK(!rc::ParseHotkeyText(L"A", key));
  CHECK(rc::ParseHotkeyText(L"`", key) && key.virtualKey == VK_OEM_3);
  CHECK(rc::ParseHotkeyText(L"Alt+~", key) && rc::FormatHotkey(key) == L"Alt+Shift+`");
  CHECK(rc::ParseHotkeyText(L"Ctrl++", key) && rc::FormatHotkey(key) == L"Ctrl+Shift+=");
  for (UINT vk : {VK_OEM_1, VK_OEM_2, VK_OEM_3, VK_OEM_4, VK_OEM_5, VK_OEM_6, VK_OEM_7,
                  VK_OEM_PLUS, VK_OEM_MINUS, VK_OEM_COMMA, VK_OEM_PERIOD}) {
    const rc::HotkeySetting symbol{MOD_CONTROL | MOD_NOREPEAT, vk, true};
    CHECK(rc::ParseHotkeyText(rc::FormatHotkey(symbol), key));
    CHECK(key.virtualKey == vk && key.modifiers == symbol.modifiers);
  }
}

void TestConfigRoundTrip() {
  wchar_t tempRoot[MAX_PATH]{};
  GetTempPathW(MAX_PATH, tempRoot);
  const auto directory = std::filesystem::path(tempRoot) /
      (L"RC-ScreenShot-tests-" + std::to_wstring(GetCurrentProcessId()));
  std::filesystem::create_directories(directory);
  rc::ScopeExit cleanup{[&] { std::error_code ignored; std::filesystem::remove_all(directory, ignored); }};
  rc::ConfigStore store(directory / L"RC-ScreenShot.exe");
  rc::AppConfig config;
  config.hotkeys.push_back({MOD_ALT | MOD_NOREPEAT, 'Q', true});
  config.burstCount = 12;
  config.burstIntervalSeconds = 0.37f;
  config.jpegQuality = 87;
  config.outputDirectory = L"我的截图";
  config.autoSaveOnCopy = true;
  config.quickCancel = true;
  config.frameEnabled = true;
  config.mosaicStyle = rc::MosaicStyle::Cover;
  config.mosaicFeather = 7.0f;
  config.text.size = 42;
  config.text.opacity = 0.75f;
  config.text.vertical = true;
  config.text.outline = false;
  config.text.outlineWidth = 3;
  config.penStabilization = .67f;
  config.lineDensity = .37f;
  config.rectangle.cornerRadius = 18;
  config.arrowOptions = {rc::ArrowKind::DashedCurve, .72f};
  config.text.color.rgba = 0x34C759FF;
  std::wstring error;
  CHECK(store.Save(config, &error));
  const rc::AppConfig loaded = store.Load(&error);
  CHECK(loaded.schemaVersion == 4);
  CHECK(loaded.hotkeys.size() == 2);
  CHECK(loaded.burstCount == 12);
  CHECK(std::abs(loaded.burstIntervalSeconds - 0.37f) < 0.001f);
  CHECK(loaded.jpegQuality == 87);
  CHECK(loaded.outputDirectory == L"我的截图");
  CHECK(loaded.autoSaveOnCopy);
  CHECK(loaded.quickCancel);
  CHECK(loaded.frameEnabled);
  CHECK(loaded.mosaicStyle == rc::MosaicStyle::Cover);
  CHECK(loaded.mosaicFeather == 7.0f);
  CHECK(loaded.text.size == 42);
  CHECK(std::abs(loaded.text.opacity - 0.75f) < 0.001f);
  CHECK(loaded.text.vertical);
  CHECK(!loaded.text.outline && loaded.text.outlineWidth == 3);
  CHECK(loaded.penStabilization == .67f);
  CHECK(loaded.lineDensity == .37f);
  CHECK(loaded.rectangle.cornerRadius == 18);
  CHECK(loaded.arrowOptions.kind == rc::ArrowKind::DashedCurve && loaded.arrowOptions.curvature == .72f);
  CHECK(loaded.text.color.rgba == 0x34C759FF);
}

void TestConfigDamagedFieldRecovery() {
  wchar_t tempRoot[MAX_PATH]{};
  GetTempPathW(MAX_PATH, tempRoot);
  const auto directory = std::filesystem::path(tempRoot) /
      (L"RC-ScreenShot-damaged-config-" + std::to_wstring(GetCurrentProcessId()));
  std::filesystem::create_directories(directory);
  rc::ScopeExit cleanup{[&] { std::error_code ignored; std::filesystem::remove_all(directory, ignored); }};
  rc::ConfigStore store(directory / L"RC-ScreenShot.exe");
  std::ofstream output(store.path(), std::ios::binary | std::ios::trunc);
  output << R"({"schemaVersion":1,"startup":{"launchAtLogin":true},"output":{"jpegQuality":"bad","autoSaveOnCopy":true}})";
  output.close();
  const rc::AppConfig loaded = store.Load();
  CHECK(loaded.launchAtLogin);
  CHECK(loaded.autoSaveOnCopy);
  CHECK(loaded.jpegQuality == 80);
  CHECK(loaded.hotkeys.size() == 2);
  CHECK(loaded.burstCount == 6);
  CHECK(std::abs(loaded.burstIntervalSeconds - 0.08f) < 0.001f);

  output.open(store.path(), std::ios::binary | std::ios::trunc);
  output << R"({"schemaVersion":4,"burst":{"count":99,"intervalSeconds":0.001}})";
  output.close();
  const rc::AppConfig clamped = store.Load();
  CHECK(clamped.burstCount == 30);
  CHECK(std::abs(clamped.burstIntervalSeconds - 0.05f) < 0.001f);
}

void TestEditorHistory() {
  rc::EditorDocument document;
  rc::PenCommand pen{{{1, 2}, {3, 4}}, {}};
  document.Add(pen);
  document.Add(rc::ShapeCommand{});
  CHECK(document.Commands().size() == 2);
  CHECK(document.Undo());
  CHECK(document.Commands().size() == 1);
  CHECK(document.Redo());
  CHECK(document.Commands().size() == 2);
  CHECK(document.Undo());
  document.Add(rc::MosaicCommand{});
  CHECK(!document.CanRedo());
  CHECK(document.Commands().size() == 2);
  document.Add(rc::TextCommand{{5, 6}, L"文字", {}});
  CHECK(document.Commands().size() == 3);
}

void TestSubtitleEditCoordinates() {
  rc::EditorDocument doc;
  doc.Add(rc::TextCommand{{4, 17}, L"删去", {}});
  doc.Add(rc::PenCommand{{{1, 8}, {3, 23}, {5, 45}}, {}});
  rc::MosaicCommand mosaic;
  mosaic.brush = false;
  mosaic.bounds = {8, 40, 36, 60};
  doc.Add(mosaic);
  CHECK(doc.Undo());
  doc.EraseRows(10, 20);
  CHECK(doc.Size() == 1 && doc.CanRedo());
  const auto& points = std::get<rc::PenCommand>(*doc.At(0)).points;
  CHECK(points[0].y == 8 && points[1].y == 10 && points[2].y == 25);
  CHECK(doc.Redo());
  const auto& rect = std::get<rc::MosaicCommand>(*doc.At(1)).bounds;
  CHECK(rect.top == 20 && rect.bottom == 40 && rect.left == 8 && rect.right == 36);
}

void TestBlankCaptureGuard() {
  rc::DesktopSnapshot snapshot;
  snapshot.virtualBounds = {0, 0, 16, 16};
  snapshot.width = 16;
  snapshot.height = 16;
  snapshot.bgraStride = snapshot.width * 4;
  snapshot.bgra.assign(static_cast<size_t>(snapshot.bgraStride * snapshot.height), 0);
  for (size_t index = 3; index < snapshot.bgra.size(); index += 4) snapshot.bgra[index] = 255;
  CHECK(rc::SnapshotIsBlank(snapshot));

  // Values below four are treated as harmless capture noise; a genuinely visible pixel must
  // make the snapshot usable.
  snapshot.bgra[8 * snapshot.bgraStride + 8 * 4 + 1] = 32;
  CHECK(!rc::SnapshotIsBlank(snapshot));

  rc::DesktopSnapshot invalid;
  CHECK(rc::SnapshotIsBlank(invalid));
}

void TestPenPressureCurve() {
  const float slow = rc::PenWidthScaleForSpeed(0.0f);
  const float medium = rc::PenWidthScaleForSpeed(500.0f);
  const float fast = rc::PenWidthScaleForSpeed(1400.0f);
  CHECK(slow > medium);
  CHECK(medium > fast);
  CHECK(fast >= 0.5f);
  CHECK(std::abs(slow - 1.35f) < 0.0001f);
  CHECK(std::abs(rc::PenWidthScaleForSpeed(700.0f) -
                 (1.35f - 0.8f * std::pow(0.5f, 1.5f))) < 0.0001f);
  CHECK(std::abs(fast - 0.55f) < 0.0001f);
  CHECK(rc::PenWidthScaleForSpeed(-100.0f) == slow);
  CHECK(rc::PenWidthScaleForSpeed(2000.0f) == fast);

  rc::StrokeSetting style;
  style.width = 10.0f;
  rc::PenCommand pen{{{0, 0}, {20, 0}, {40, 0}}, style, {1.35f, 0.9f, 0.55f}};
  CHECK(std::abs(rc::PenPointWidth(pen, 0) - 13.5f) < 0.01f);
  CHECK(std::abs(rc::PenPointWidth(pen, 2) - 5.5f) < 0.01f);
  CHECK(std::abs(rc::PenMaximumWidth(pen) - 13.5f) < 0.01f);
}

void TestPenSnapAndLineDensity() {
  constexpr int width = 60, height = 44, stride = width * 4 + 8;
  std::vector<uint8_t> pixels(stride * height, 0);
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; ++x) {
      pixels[y * stride + x * 4] = x >= 24 ? 200 : 0;
      pixels[y * stride + x * 4 + 1] = y >= 18 ? 150 : 0;
    }
  }
  const auto vertical = rc::SnapPenPoint(pixels, width, height, stride, {19, 28}, {0, 3});
  const auto horizontal = rc::SnapPenPoint(pixels, width, height, stride, {40, 21}, {3, 0});
  CHECK(vertical.x == 24 && vertical.y == 28);
  CHECK(horizontal.x == 40 && horizontal.y == 18);
  const auto blank = rc::SnapPenPoint(pixels, width, height, stride, {3, 2}, {1, 1});
  CHECK(blank.x == 3 && blank.y == 2);
  std::fill(pixels.begin(), pixels.end(), 0);
  for (int y = 0; y < height; ++y) pixels[y * stride + y * 4] = 255;
  const auto diagonal = rc::SnapPenPoint(pixels, width, height, stride, {16, 20}, {2, 2});
  CHECK(std::abs(diagonal.x - diagonal.y) <= 1.f);
  rc::ShapeCommand line{rc::ShapeKind::Line, {10, 10}, {260, 10}};
  CHECK(rc::MakeLinePattern(line).gap == 0);
  line.lineDensity = 0;
  const auto sparse = rc::MakeLinePattern(line);
  CHECK(sparse.gap > 20 && sparse.dash > 0);
  CHECK(rc::HitLine(line, line.start, 5) && rc::HitLine(line, line.end, 5));
  CHECK(!rc::HitLine(line, {10 + sparse.dash + sparse.gap / 2, 10}, 5));
  line.lineDensity = .6f;
  CHECK(rc::MakeLinePattern(line).gap < sparse.gap);
}

void TestAnnotationGeometry() {
  rc::ShapeCommand shape{rc::ShapeKind::Rectangle, {100, 50}, {20, 10}};
  shape.style.cornerRadius = 80;
  CHECK(rc::CornerRadius(shape) == 20);
  shape.kind = rc::ShapeKind::Arrow;
  rc::InitializeArrow(shape, {rc::ArrowKind::Curve, .8f});
  const auto path = rc::MakeArrowPath(shape);
  CHECK(rc::DistanceToSegment(path.At(.25f), shape.start, shape.end) > 1);
  CHECK(rc::MakeArrowPath(shape).controlA.x == path.controlA.x);
  shape.arrow.curvature = 0;
  CHECK(rc::DistanceToSegment(rc::MakeArrowPath(shape).At(.25f), shape.start, shape.end) < .001f);
  shape.arrow = {rc::ArrowKind::Curve, .8f};
  rc::SetArrowBendHandle(shape, {62, 55});
  const auto bent = rc::MakeArrowPath(shape);
  CHECK(std::hypot(bent.bendHandle.x - 62, bent.bendHandle.y - 55) < .01f);
  shape.arrow.kind = rc::ArrowKind::DashedCurve;
  rc::SetArrowBendHandle(shape, {66, 42});
  const auto dashed = rc::MakeArrowPath(shape);
  CHECK(std::hypot(dashed.bendHandle.x - 66, dashed.bendHandle.y - 42) < .01f);
  rc::PenCommand pen{{{0, 0}, {4, 4}, {8, 0}}, {}, {}, 0};
  CHECK(rc::PenTrace(pen)[1].point.y == 4);
  pen.stabilization = 1;
  const auto points = rc::PenTrace(pen);
  CHECK(points.front().point.x == 0 && points.back().point.x == 8 && points[1].point.y < 4);
}

void TestMosaicPreviewPatch() {
  constexpr int width = 55, height = 43, stride = width * 4 + 5;
  std::vector<uint8_t> source(static_cast<size_t>(stride) * height, 0xA5);
  for (int y = 0; y < height; ++y) for (int x = 0; x < width; ++x) {
    uint8_t* p = source.data() + static_cast<size_t>(y * stride + x * 4);
    p[0] = static_cast<uint8_t>((x * 7 + y * 3) % 256);
    p[1] = static_cast<uint8_t>((x * 2 + y * 11) % 256);
    p[2] = static_cast<uint8_t>((x * 13 + y) % 256);
    p[3] = 255;
  }
  rc::MosaicCommand mosaic;
  mosaic.brush = false;
  mosaic.bounds = {13, 8, 41, 34};
  mosaic.pixelSize = 9;
  mosaic.noiseSeed = 1234;
  for (rc::MosaicStyle style : {rc::MosaicStyle::Pixel, rc::MosaicStyle::Blur,
                                rc::MosaicStyle::Cover}) {
    mosaic.style = style;
    mosaic.feather = style == rc::MosaicStyle::Cover ? 0.f : 6.f;
    mosaic.blurRadius = 5.f;
    const auto patch = rc::BuildMosaicPreview(source.data(), width, height, stride, mosaic);
    auto full = source;
    std::vector<rc::EditCommand> commands{mosaic};
    rc::ApplyMosaics(full, width, height, stride, commands);
    CHECK(patch.width > 0 && patch.height > 0);
    CHECK(patch.left >= 0 && patch.top >= 0);
    CHECK(patch.left + patch.width <= width && patch.top + patch.height <= height);
    CHECK(patch.bgra.size() == static_cast<size_t>(patch.width) * patch.height * 4);
    if (patch.width <= 0 || patch.height <= 0 || patch.left < 0 || patch.top < 0 ||
        patch.left + patch.width > width || patch.top + patch.height > height ||
        patch.bgra.size() != static_cast<size_t>(patch.width) * patch.height * 4) continue;
    for (int y = 0; y < patch.height; ++y) {
      const auto* local = patch.bgra.data() + static_cast<size_t>(y * patch.width) * 4;
      const auto* expected = full.data() +
          static_cast<size_t>((patch.top + y) * stride + patch.left * 4);
      CHECK(std::equal(local, local + static_cast<size_t>(patch.width) * 4, expected));
    }
  }
}

rc::CroppedImage MakeSubtitleFrame(int phase, int caption) {
  constexpr int width = 120, height = 60;
  rc::CroppedImage frame;
  frame.width = width; frame.height = height; frame.stride = width * 4;
  frame.bgra.resize(static_cast<size_t>(frame.stride) * height);
  for (int y = 0; y < height; ++y) for (int x = 0; x < width; ++x) {
    const auto offset = static_cast<size_t>(y * frame.stride + x * 4);
    const uint8_t shade = static_cast<uint8_t>(17 + (x * 3 + y * 5 + phase * 7) % 12);
    frame.bgra[offset] = shade;
    frame.bgra[offset + 1] = shade + 2;
    frame.bgra[offset + 2] = shade + 3;
    frame.bgra[offset + 3] = 255;
  }
  if (caption == 0) return frame;
  const int left = caption == 1 ? 20 : 34;
  const int stems = caption == 1 ? 6 : 4;
  for (int stem = 0; stem < stems; ++stem) {
    const int x0 = left + stem * 15;
    const int thickness = 2 + stem % 3;
    for (int y = 30; y < 39; ++y) for (int x = x0; x < x0 + thickness; ++x) {
      const auto offset = static_cast<size_t>(y * frame.stride + x * 4);
      frame.bgra[offset] = 236; frame.bgra[offset + 1] = 241;
      frame.bgra[offset + 2] = 248;
    }
    for (int y = 39; y < 41; ++y) for (int x = x0; x < x0 + 8; ++x) {
      const auto offset = static_cast<size_t>(y * frame.stride + x * 4);
      frame.bgra[offset] = 236; frame.bgra[offset + 1] = 241;
      frame.bgra[offset + 2] = 248;
    }
  }
  return frame;
}

void TestSubtitleCollector() {
  constexpr int top = 20, bottom = 48;
  rc::SubtitleCollector collector(top, bottom);
  rc::CroppedImage output;
  const auto first = MakeSubtitleFrame(0, 1);
  const auto stable = MakeSubtitleFrame(1, 1);
  CHECK(collector.Push(first, output, 200) == rc::SubtitleUpdate::Pending);
  CHECK(collector.Count() == 0);
  CHECK(collector.Push(stable, output, 200) == rc::SubtitleUpdate::Added);
  CHECK(collector.Count() == 1);
  CHECK(output.width == first.width && output.height == bottom);
  CHECK(output.stride == first.width * 4);
  CHECK(output.bgra.size() == static_cast<size_t>(output.stride) * output.height);
  if (output.bgra.size() == static_cast<size_t>(stable.stride) * bottom)
    CHECK(std::equal(output.bgra.begin(), output.bgra.end(), stable.bgra.begin()));

  CHECK(collector.Push(MakeSubtitleFrame(2, 1), output, 200) == rc::SubtitleUpdate::Pending);
  CHECK(collector.Push(MakeSubtitleFrame(3, 0), output, 200) == rc::SubtitleUpdate::Pending);
  CHECK(collector.Count() == 1 && output.height == bottom);
  CHECK(collector.Push(MakeSubtitleFrame(4, 2), output, 200) == rc::SubtitleUpdate::Pending);
  const auto next = MakeSubtitleFrame(5, 2);
  CHECK(collector.Push(next, output, 200) == rc::SubtitleUpdate::Added);
  CHECK(collector.Count() == 2);
  CHECK(output.height == bottom + 1 + bottom - top);
  CHECK(output.bgra.size() == static_cast<size_t>(output.stride) * output.height);
  for (int y = top; y < bottom && output.stride == first.stride &&
       output.height == bottom + 1 + bottom - top &&
       output.bgra.size() == static_cast<size_t>(output.stride) * output.height; ++y) {
    const auto* actual = output.bgra.data() + static_cast<size_t>(bottom + 1 + y - top) * output.stride;
    const auto* expected = next.bgra.data() + static_cast<size_t>(y) * next.stride;
    CHECK(std::equal(actual, actual + output.stride, expected));
  }

  rc::SubtitleCollector limited(top, bottom);
  rc::CroppedImage shortOutput;
  auto shortStable = stable;
  shortStable.height = bottom;
  shortStable.bgra.resize(static_cast<size_t>(shortStable.stride) * bottom);
  CHECK(limited.Push(first, shortOutput, bottom) == rc::SubtitleUpdate::Pending);
  CHECK(limited.Push(shortStable, shortOutput, bottom) == rc::SubtitleUpdate::Added);
  CHECK(limited.Push(MakeSubtitleFrame(4, 2), shortOutput, bottom) == rc::SubtitleUpdate::Pending);
  CHECK(limited.Push(next, shortOutput, bottom) == rc::SubtitleUpdate::Limit);
  CHECK(limited.Count() == 1 && shortOutput.height == bottom);

  rc::SubtitleCollector bandCollector(top, bottom);
  rc::CroppedImage bandOutput;
  CHECK(bandCollector.Push(first, bandOutput, 200) == rc::SubtitleUpdate::Pending);
  CHECK(bandCollector.Push(stable, bandOutput, 200) == rc::SubtitleUpdate::Added);
  const auto bandA = rc::CropStitchedPixels(MakeSubtitleFrame(4, 2).bgra.data(),
      first.width, first.height, first.stride, 0, top, first.width, bottom);
  const auto bandB = rc::CropStitchedPixels(next.bgra.data(),
      next.width, next.height, next.stride, 0, top, next.width, bottom);
  CHECK(bandCollector.Push(bandA, bandOutput, 200) == rc::SubtitleUpdate::Pending);
  CHECK(bandCollector.Push(bandB, bandOutput, 200) == rc::SubtitleUpdate::Added);
  CHECK(bandCollector.Count() == 2 && bandOutput.height == bottom + 1 + bottom - top);
  if (bandOutput.stride == bandB.stride && bandOutput.height == bottom + 1 + bottom - top &&
      bandOutput.bgra.size() == static_cast<size_t>(bandOutput.stride) * bandOutput.height) {
    const auto* appended = bandOutput.bgra.data() + static_cast<size_t>(bottom + 1) * bandOutput.stride;
    CHECK(std::equal(appended, appended + bandB.bgra.size(), bandB.bgra.begin()));
  }

  rc::SubtitleCollector manualCollector(top, bottom);
  rc::CroppedImage manualOutput;
  const auto blank = MakeSubtitleFrame(6, 0);
  CHECK(manualCollector.Push(blank, manualOutput, 200, true) == rc::SubtitleUpdate::Added);
  CHECK(manualCollector.Count() == 1 && manualOutput.height == bottom);
  if (manualOutput.bgra.size() == static_cast<size_t>(blank.stride) * bottom)
    CHECK(std::equal(manualOutput.bgra.begin(), manualOutput.bgra.end(), blank.bgra.begin()));
}

rc::CroppedImage MakeFontSubtitleFrame(int frameNumber, int scene, const wchar_t* caption) {
  const int width = scene == 1 ? 1920 : 1280;
  const int height = scene == 1 ? 1080 : 720;
  const int top = scene == 1 ? 910 : 590;
  rc::CroppedImage frame{width, height, width * 4};
  frame.bgra.resize(static_cast<size_t>(frame.stride) * height);
  const auto mix = [](uint32_t value) {
    value ^= value >> 16; value *= 0x7feb352du; value ^= value >> 15;
    value *= 0x846ca68bu; value ^= value >> 16; return value;
  };
  for (int y = 0; y < height; ++y) for (int x = 0; x < width; ++x) {
    const int shift = scene == 2 ? frameNumber / 7 * 11 : frameNumber;
    const uint32_t tile = scene == 0
        ? mix(static_cast<uint32_t>(x / 4) * 43711u ^ static_cast<uint32_t>(y / 5) * 9176u)
        : mix(static_cast<uint32_t>((x + shift * 17) / 12) * 7919u ^
              static_cast<uint32_t>((y + shift * 11) / 12) * 104729u);
    const uint32_t color = scene == 1
        ? mix(tile ^ static_cast<uint32_t>((x + frameNumber * 29) / 4) * 31u ^
              static_cast<uint32_t>((y + frameNumber * 19) / 4) * 131u) : tile;
    auto* pixel = frame.bgra.data() + static_cast<size_t>(y * frame.stride + x * 4);
    pixel[0] = scene == 0 ? ((tile & 1) ? 246 : 8) : static_cast<uint8_t>(color);
    pixel[1] = scene == 0 ? pixel[0] : static_cast<uint8_t>(color >> 8);
    pixel[2] = scene == 0 ? pixel[0] : static_cast<uint8_t>(color >> 16);
    pixel[3] = 255;
  }
  if (!caption || !*caption) return frame;
  HDC dc = CreateCompatibleDC(nullptr);
  BITMAPINFO info{};
  info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  info.bmiHeader.biWidth = width; info.bmiHeader.biHeight = -height;
  info.bmiHeader.biPlanes = 1; info.bmiHeader.biBitCount = 32;
  uint8_t* bits = nullptr;
  HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS,
                                     reinterpret_cast<void**>(&bits), nullptr, 0);
  CHECK(dc && bitmap && bits);
  if (!dc || !bitmap || !bits) {
    if (bitmap) DeleteObject(bitmap);
    if (dc) DeleteDC(dc);
    return frame;
  }
  const HGDIOBJ oldBitmap = SelectObject(dc, bitmap);
  std::copy(frame.bgra.begin(), frame.bgra.end(), bits);
  HFONT font = CreateFontW(scene == 1 ? -57 : -40, 0, 0, 0, FW_BOLD,
                           FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                           CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei");
  CHECK(font != nullptr);
  if (font) {
    const HGDIOBJ oldFont = SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    const int length = lstrlenW(caption);
    SIZE size{};
    GetTextExtentPoint32W(dc, caption, length, &size);
    const int px = (width - size.cx) / 2, py = top + 22;
    SetTextColor(dc, RGB(4, 5, 8));
    for (int dy = -2; dy <= 2; ++dy) for (int dx = -2; dx <= 2; ++dx)
      if (dx * dx + dy * dy <= 5) TextOutW(dc, px + dx, py + dy, caption, length);
    SetTextColor(dc, RGB(250, 251, 255));
    TextOutW(dc, px, py, caption, length);
    SelectObject(dc, oldFont);
    DeleteObject(font);
  }
  std::copy(bits, bits + frame.bgra.size(), frame.bgra.begin());
  for (size_t i = 3; i < frame.bgra.size(); i += 4) frame.bgra[i] = 255;
  SelectObject(dc, oldBitmap); DeleteObject(bitmap); DeleteDC(dc);
  return frame;
}

void TestSubtitleSeamsAndThickStrokes() {
  // Dark seams stay still across frames while the surrounding fabric moves.
  // Real caption strokes here are wider than the ordinary narrow-ink filter.
  rc::SubtitleCollector collector(12, 80);
  rc::CroppedImage output;
  for (int i = 0; i < 10; ++i) {
    rc::CroppedImage frame{720, 80, 720 * 4};
    frame.bgra.resize(size_t(frame.stride) * frame.height);
    const bool caption = (i >= 2 && i <= 4) || i >= 7;
    for (int y = 0; y < frame.height; ++y) for (int x = 0; x < frame.width; ++x) {
      const bool seam = y >= 24 && y < 64 && x >= 60 && x < 180 && x % 12 < 4;
      int shade = seam ? 24 : 122 + (x + y + 5 * i) % 30;
      if (caption && y >= 26 && y < 60 && x >= 236 && x < 532) {
        const int u = (x - 236 + (i >= 7 ? 12 : 0)) % 32;
        if (u < 21) shade = u >= 4 && u < 17 ? 249 : 7;
      }
      auto* p = frame.bgra.data() + y * frame.stride + x * 4;
      p[0] = p[1] = p[2] = static_cast<uint8_t>(shade);
      p[3] = 255;
    }
    const auto result = collector.Push(frame, output, 1000);
    CHECK(result == ((i == 3 || i == 8) ? rc::SubtitleUpdate::Added : rc::SubtitleUpdate::Pending));
  }
  CHECK(collector.Count() == 2);
}

void TestRenderedSubtitleStressRegressions() {
  rc::CroppedImage output;
  rc::SubtitleCollector grid(590, 690);
  for (int i = 0; i < 10; ++i)
    CHECK(grid.Push(MakeFontSubtitleFrame(i, 0, nullptr), output, 10000) ==
          rc::SubtitleUpdate::Pending);
  CHECK(grid.Count() == 0);

  rc::SubtitleCollector moving(910, 1020);
  for (int i = 0; i < 12; ++i)
    moving.Push(MakeFontSubtitleFrame(i, 1,
        L"背景剧烈运动，文字始终完全不变  Fixed caption"), output, 10000);
  CHECK(moving.Count() == 1);

  output = {};
  rc::SubtitleCollector changed(590, 690);
  for (int i = 0; i < 12; ++i)
    changed.Push(MakeFontSubtitleFrame(i, 2, L"今天晚上我们先回家。"), output, 10000);
  for (int i = 12; i < 24; ++i)
    changed.Push(MakeFontSubtitleFrame(i, 2, L"今天晚上我们先出发。"), output, 10000);
  CHECK(changed.Count() == 2);
}

void TestTextRendering() {
  rc::DesktopSnapshot snapshot;
  snapshot.virtualBounds = {0, 0, 240, 120};
  snapshot.width = 240; snapshot.height = 120; snapshot.bgraStride = 240 * 4;
  snapshot.bgra.resize(static_cast<size_t>(snapshot.bgraStride * snapshot.height), 255);
  snapshot.hdrRgba.resize(static_cast<size_t>(snapshot.width * snapshot.height * 4), rc::FloatToHalf(1.0f));
  rc::EditorDocument document;
  rc::TextSetting style;
  style.color.rgba = 0xFF0000FF; style.size = 36; style.vertical = false;
  document.Add(rc::TextCommand{{12, 10}, L"RC文字", style});
  rc::ImageExporter exporter;
  rc::RenderedImage image;
  rc::AppConfig config;
  std::wstring error;
  CHECK(exporter.Render(snapshot, snapshot.virtualBounds, document, config, image, error));
  size_t redPixels = 0;
  for (size_t i = 0; i + 3 < image.bgra.size(); i += 4) {
    if (image.bgra[i + 2] > 180 && image.bgra[i + 1] < 180 && image.bgra[i] < 180) ++redPixels;
  }
  CHECK(redPixels > 20);

  // CRLF from the multiline text editor must render as two visual lines:
  // red glyph pixels have to reach the second-line band near y >= 54.
  rc::EditorDocument multilineDocument;
  multilineDocument.Add(rc::TextCommand{{12, 10}, L"第一行\r\n第二行", style});
  CHECK(exporter.Render(snapshot, snapshot.virtualBounds, multilineDocument, config,
                        image, error));
  bool firstLinePixels = false, secondLinePixels = false;
  for (int y = 0; y < image.height; ++y) {
    for (int x = 0; x < image.width; ++x) {
      const size_t offset = static_cast<size_t>(y * image.stride + x * 4);
      if (image.bgra[offset + 2] > 180 && image.bgra[offset + 1] < 180 &&
          image.bgra[offset] < 180) {
        if (y < 48) firstLinePixels = true;
        if (y >= 54) secondLinePixels = true;
      }
    }
  }
  CHECK(firstLinePixels);
  CHECK(secondLinePixels);

  // A pen path exercises the Direct2D geometry/stroke factory domain used by the editor.
  // Keep this regression test next to text rendering because both are exported vector content.
  rc::EditorDocument penDocument;
  rc::StrokeSetting penStyle;
  penStyle.color.rgba = 0xFF0000FF;
  penStyle.width = 8.0f;
  penDocument.Add(rc::PenCommand{{{20, 70}, {60, 70}, {100, 82}}, penStyle,
                                 {1.35f, 0.9f, 0.55f}});
  error.clear();
  CHECK(exporter.Render(snapshot, snapshot.virtualBounds, penDocument, config, image, error));
  size_t penPixels = 0;
  for (size_t i = 0; i + 3 < image.bgra.size(); i += 4) {
    if (image.bgra[i + 2] > 180 && image.bgra[i + 1] < 180 && image.bgra[i] < 180) ++penPixels;
  }
  CHECK(penPixels > 30);
}

void TestExportUsesFrameAsShadow() {
  rc::DesktopSnapshot snapshot;
  snapshot.virtualBounds = {0, 0, 32, 20};
  snapshot.width = 32; snapshot.height = 20; snapshot.bgraStride = 32 * 4;
  snapshot.bgra.resize(static_cast<size_t>(snapshot.bgraStride * snapshot.height));
  for (size_t i = 0; i < snapshot.bgra.size(); i += 4) {
    snapshot.bgra[i] = 12; snapshot.bgra[i + 1] = 34;
    snapshot.bgra[i + 2] = 56; snapshot.bgra[i + 3] = 255;
  }
  rc::AppConfig config;
  config.frameEnabled = true;
  config.frame.width = 12.0f;
  config.frame.color.rgba = 0xFF0000FF;
  rc::RenderedImage image;
  std::wstring error;
  CHECK(rc::ImageExporter{}.Render(snapshot, snapshot.virtualBounds, rc::EditorDocument{},
                                   config, image, error));
  CHECK(image.width == snapshot.width + 36 && image.height == snapshot.height + 36);
  const size_t sourceTopLeft = static_cast<size_t>(18 * image.stride + 18 * 4);
  CHECK(image.bgra[sourceTopLeft] == 12 && image.bgra[sourceTopLeft + 1] == 34 &&
        image.bgra[sourceTopLeft + 2] == 56);
  size_t redPixels = 0;
  for (size_t i = 0; i + 3 < image.bgra.size(); i += 4) {
    if (image.bgra[i + 2] > 180 && image.bgra[i + 1] < 80 && image.bgra[i] < 80) ++redPixels;
  }
  CHECK(redPixels == 0);

  const auto alpha = [&](int x, int y) { return image.bgra[y * image.stride + x * 4 + 3]; };
  CHECK(alpha(0, 0) == 0 && alpha(34, 18) == 255);
  CHECK(alpha(34, 17) > 0 && alpha(34, 17) < alpha(34, 38) && alpha(34, 38) < 128);
  for (int y = 39; y < image.height; ++y) CHECK(alpha(34, y) <= alpha(34, y - 1));
  CHECK(alpha(34, image.height - 1) == 0);
  config.frameEnabled = false;
  CHECK(rc::ImageExporter{}.Render(snapshot, snapshot.virtualBounds, {}, config, image, error));
  CHECK(image.width == snapshot.width && image.height == snapshot.height);
  CHECK(image.bgra == snapshot.bgra);
}

void TestMosaic() {
  constexpr int width = 32, height = 32, stride = width * 4;
  std::vector<uint8_t> image(static_cast<size_t>(stride * height));
  for (int y = 0; y < height; ++y) for (int x = 0; x < width; ++x) {
    uint8_t* p = image.data() + y * stride + x * 4;
    p[0] = static_cast<uint8_t>(x * 7); p[1] = static_cast<uint8_t>(y * 7); p[2] = 120; p[3] = 255;
  }
  const auto original = image;
  rc::MosaicCommand mosaic;
  mosaic.noiseSeed = 0;
  mosaic.brush = false; mosaic.bounds = {8, 8, 24, 24}; mosaic.pixelSize = 8;
  std::vector<rc::EditCommand> commands{mosaic};
  rc::ApplyMosaics(image, width, height, stride, commands);
  CHECK(image[0] == original[0]);
  CHECK(image[10 * stride + 10 * 4] != original[10 * stride + 10 * 4]);
  CHECK(image[10 * stride + 10 * 4] == image[11 * stride + 11 * 4]);

  image = original;
  mosaic.brush = true;
  mosaic.points = {{16, 16}};
  mosaic.bounds = {};
  mosaic.brushSize = 10.0f;
  mosaic.pixelSize = 4;
  rc::ApplyMosaics(image, width, height, stride, commands);
  CHECK(image[16 * stride + 16 * 4] != original[16 * stride + 16 * 4]);
  CHECK(image[0] == original[0]);

  image = original;
  mosaic.style = rc::MosaicStyle::Blur;
  mosaic.blurRadius = 6.0f;
  rc::ApplyMosaics(image, width, height, stride, commands);
  CHECK(image[16 * stride + 16 * 4] != original[16 * stride + 16 * 4]);
}

void TestMosaicBlur() {
  // A vertical bar (B=200) on a flat background (B=50) makes the blur visibly non-invariant:
  // a masked pixel just left of the bar blends the two, while far pixels stay untouched.
  // Keep seven bytes of row padding so the implementation is exercised with a stride
  // that is not width*4; those bytes must remain untouched by either blur pass.
  constexpr int width = 48, height = 48, stride = width * 4 + 7;
  std::vector<uint8_t> image(static_cast<size_t>(stride * height), 0xA5);
  for (int y = 0; y < height; ++y) for (int x = 0; x < width; ++x) {
    uint8_t* p = image.data() + static_cast<size_t>(y * stride + x * 4);
    p[0] = (x >= 16 && x < 32) ? 200 : 50;
    p[1] = 120; p[2] = 120; p[3] = 255;
  }
  const auto original = image;
  rc::MosaicCommand mosaic;
  mosaic.noiseSeed = 0;
  mosaic.brush = false; mosaic.bounds = {8, 8, 40, 40};
  mosaic.style = rc::MosaicStyle::Blur; mosaic.blurRadius = 5.0f;
  std::vector<rc::EditCommand> commands{mosaic};
  rc::ApplyMosaics(image, width, height, stride, commands);

  // (12,24) is inside the mask and 4px left of the bar; blurring must pull the two colors
  // together, so the channel sits strictly between the background (50) and the bar (200).
  const uint8_t* blended = image.data() + static_cast<size_t>(24 * stride + 12 * 4);
  CHECK(blended[0] > 60 && blended[0] < 190);
  CHECK(blended[0] != original[24 * stride + 12 * 4]);
  CHECK(blended[1] == 120 && blended[2] == 120 && blended[3] == 255);
  // The final low-resolution [1,2,1] pass should spread the transition over
  // neighboring samples rather than leave a one-pixel pulse.  Keep this
  // assertion in channel space so it also catches accidental alpha/stride
  // writes without depending on a particular mip level count.
  const auto blueAt = [&](int x) -> int {
    return image[static_cast<size_t>(24 * stride + x * 4)];
  };
  const int edge0 = blueAt(12);
  const int edge1 = blueAt(13);
  const int edge2 = blueAt(14);
  CHECK(edge0 < edge1 && edge1 < edge2);
  CHECK(edge1 - edge0 < 48 && edge2 - edge1 < 48);
  // Far from the mask nothing changed.
  for (int y = 0; y < 4; ++y) for (int x = 0; x < 4; ++x) {
    const uint8_t* p = image.data() + static_cast<size_t>(y * stride + x * 4);
    const uint8_t* o = original.data() + static_cast<size_t>(y * stride + x * 4);
    CHECK(p[0] == o[0] && p[1] == o[1] && p[2] == o[2] && p[3] == o[3]);
  }
  // Every pixel outside the rectangular mask and every row-padding byte must be
  // byte-for-byte identical to the source image.
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; ++x) {
      if (x >= 8 && x < 40 && y >= 8 && y < 40) continue;
      const uint8_t* p = image.data() + static_cast<size_t>(y * stride + x * 4);
      const uint8_t* o = original.data() + static_cast<size_t>(y * stride + x * 4);
      CHECK(std::equal(p, p + 4, o));
    }
    CHECK(std::equal(image.data() + static_cast<size_t>(y * stride + width * 4),
                     image.data() + static_cast<size_t>((y + 1) * stride),
                     original.data() + static_cast<size_t>(y * stride + width * 4)));
  }

  // Brush blur must also alter the stroke pixels without a crash or buffer overrun. (16,16)
  // sits on the bar edge, so blurring pulls the background into it.
  image = original;
  mosaic.brush = true;
  mosaic.points = {{16, 16}};
  mosaic.bounds = {};
  mosaic.brushSize = 10.0f;
  commands[0] = mosaic;
  rc::ApplyMosaics(image, width, height, stride, commands);
  CHECK(image[16 * stride + 16 * 4] != original[16 * stride + 16 * 4]);
  CHECK(image[0] == original[0]);
  for (int y = 0; y < height; ++y) {
    CHECK(std::equal(image.data() + static_cast<size_t>(y * stride + width * 4),
                     image.data() + static_cast<size_t>((y + 1) * stride),
                     original.data() + static_cast<size_t>(y * stride + width * 4)));
  }
}

void TestMosaicFeather() {
  CHECK(rc::RectMosaicFeather(rc::MosaicStyle::Pixel, 16, 6.0f) == 16.0f);
  CHECK(rc::RectMosaicFeather(rc::MosaicStyle::Blur, 16, 6.0f) == 12.0f);
  CHECK(rc::RectMosaicFeather(rc::MosaicStyle::Pixel, 128, 64.0f) == 32.0f);
  CHECK(rc::RectMosaicFeather(rc::MosaicStyle::Blur, 128, 64.0f) == 32.0f);

  constexpr int width = 32, height = 32, stride = width * 4;
  std::vector<uint8_t> image(static_cast<size_t>(stride * height));
  for (int y = 0; y < height; ++y) for (int x = 0; x < width; ++x) {
    uint8_t* p = image.data() + y * stride + x * 4;
    p[0] = static_cast<uint8_t>(x * 7); p[1] = static_cast<uint8_t>(y * 7); p[2] = 120; p[3] = 255;
  }
  const auto original = image;

  rc::MosaicCommand mosaic;
  mosaic.noiseSeed = 0;
  mosaic.brush = false;
  mosaic.bounds = {8, 8, 24, 24};
  mosaic.pixelSize = 8;
  mosaic.feather = 8.0f;  // 4px band on either side of every edge
  std::vector<rc::EditCommand> commands{mosaic};
  rc::ApplyMosaics(image, width, height, stride, commands);

  const auto pixel = [&](int x, int y) -> const uint8_t* {
    return image.data() + static_cast<size_t>(y * stride + x * 4);
  };
  const auto sourcePixel = [&](int x, int y) -> const uint8_t* {
    return original.data() + static_cast<size_t>(y * stride + x * 4);
  };
  const auto blockAverage = [&](int x0, int y0, int x1, int y1) -> std::array<int, 4> {
    int sum[4]{}; int count = 0;
    for (int y = y0; y < y1; ++y) for (int x = x0; x < x1; ++x) {
      const uint8_t* p = sourcePixel(x, y);
      for (int c = 0; c < 4; ++c) sum[c] += p[c];
      ++count;
    }
    return {sum[0] / count, sum[1] / count, sum[2] / count, sum[3] / count};
  };

  // Deep interior (>= 4px inside the edge) is fully tiled.
  const std::array<int, 4> innerAverage = blockAverage(8, 8, 16, 16);
  for (int c = 0; c < 4; ++c) {
    CHECK(pixel(12, 12)[c] == innerAverage[c]);
    CHECK(pixel(13, 12)[c] == innerAverage[c]);
  }
  // A pixel in the soft band (x=7 is half a pixel outside the edge) must sit
  // strictly between its original color and the tile average.
  const std::array<int, 4> edgeAverage = blockAverage(0, 8, 8, 16);
  for (int c = 0; c < 2; ++c) {
    const int originalChannel = sourcePixel(7, 12)[c];
    const int tileChannel = edgeAverage[c];
    CHECK(static_cast<int>(pixel(7, 12)[c]) != originalChannel);
    CHECK(static_cast<int>(pixel(7, 12)[c]) > std::min(tileChannel, originalChannel));
    CHECK(static_cast<int>(pixel(7, 12)[c]) < std::max(tileChannel, originalChannel));
  }
  // Pixels beyond the feather band are byte-for-byte untouched.
  for (int y = 0; y < height; ++y) for (int x = 0; x < width; ++x) {
    if (x >= 4 && x < 28 && y >= 4 && y < 28) continue;
    const uint8_t* p = pixel(x, y);
    const uint8_t* o = sourcePixel(x, y);
    CHECK(std::equal(p, p + 4, o));
  }

  // feather == 0 restores the legacy hard edge: immediately outside the
  // rectangle nothing changes, the interior is still tiled.
  image = original;
  mosaic.feather = 0.0f;
  commands[0] = mosaic;
  rc::ApplyMosaics(image, width, height, stride, commands);
  for (int y = 0; y < height; ++y) for (int x = 0; x < width; ++x) {
    if (x >= 8 && x < 24 && y >= 8 && y < 24) continue;
    const uint8_t* p = pixel(x, y);
    const uint8_t* o = sourcePixel(x, y);
    CHECK(std::equal(p, p + 4, o));
  }
  CHECK(pixel(12, 12)[0] == innerAverage[0]);

  // Blur style: the soft band leaks the blurred result past the rectangle,
  // while pixels past the band remain pristine.
  constexpr int blurWidth = 48, blurHeight = 48, blurStride = blurWidth * 4 + 7;
  std::vector<uint8_t> blurred(static_cast<size_t>(blurStride * blurHeight), 0xA5);
  for (int y = 0; y < blurHeight; ++y) for (int x = 0; x < blurWidth; ++x) {
    uint8_t* p = blurred.data() + static_cast<size_t>(y * blurStride + x * 4);
    p[0] = (x >= 16 && x < 32) ? 200 : 50;
    p[1] = 120; p[2] = 120; p[3] = 255;
  }
  const auto blurredOriginal = blurred;
  rc::MosaicCommand blurMosaic;
  blurMosaic.noiseSeed = 0;
  blurMosaic.brush = false;
  blurMosaic.bounds = {8, 8, 40, 40};
  blurMosaic.style = rc::MosaicStyle::Blur;
  blurMosaic.blurRadius = 5.0f;
  blurMosaic.feather = 10.0f;  // 5px band outside the rect
  std::vector<rc::EditCommand> blurCommands{blurMosaic};
  rc::ApplyMosaics(blurred, blurWidth, blurHeight, blurStride, blurCommands);

  int leakedPixels = 0;
  for (int y = 16; y < 32; ++y) for (int x = 3; x < 8; ++x) {
    const uint8_t* p = blurred.data() + static_cast<size_t>(y * blurStride + x * 4);
    const uint8_t* o = blurredOriginal.data() + static_cast<size_t>(y * blurStride + x * 4);
    if (!std::equal(p, p + 4, o)) ++leakedPixels;
  }
  CHECK(leakedPixels > 0);
  // Everything beyond the outer edge of the band is untouched...
  for (int y = 0; y < blurHeight; ++y) for (int x = 0; x < blurWidth; ++x) {
    if (x >= 3 && x < 45 && y >= 3 && y < 45) continue;
    const uint8_t* p = blurred.data() + static_cast<size_t>(y * blurStride + x * 4);
    const uint8_t* o = blurredOriginal.data() + static_cast<size_t>(y * blurStride + x * 4);
    CHECK(std::equal(p, p + 4, o));
  }
  // ...and row padding bytes are never written.
  for (int y = 0; y < blurHeight; ++y) {
    CHECK(std::equal(blurred.data() + static_cast<size_t>(y * blurStride + blurWidth * 4),
                     blurred.data() + static_cast<size_t>((y + 1) * blurStride),
                     blurredOriginal.data() + static_cast<size_t>(y * blurStride + blurWidth * 4)));
  }

  // Hard-edge blur still writes strictly inside the rectangle.
  blurred = blurredOriginal;
  blurMosaic.feather = 0.0f;
  blurCommands[0] = blurMosaic;
  rc::ApplyMosaics(blurred, blurWidth, blurHeight, blurStride, blurCommands);
  for (int y = 0; y < blurHeight; ++y) for (int x = 0; x < blurWidth; ++x) {
    if (x >= 8 && x < 40 && y >= 8 && y < 40) continue;
    const uint8_t* p = blurred.data() + static_cast<size_t>(y * blurStride + x * 4);
    const uint8_t* o = blurredOriginal.data() + static_cast<size_t>(y * blurStride + x * 4);
    CHECK(std::equal(p, p + 4, o));
  }
}

void TestMosaicCoverAndNoise() {
  constexpr int width = 40, height = 32, stride = width * 4;
  std::vector<uint8_t> source(static_cast<size_t>(stride * height), 0);
  for (int y = 0; y < height; ++y) for (int x = 0; x < width; ++x) {
    uint8_t* p = source.data() + static_cast<size_t>(y * stride + x * 4);
    p[0] = static_cast<uint8_t>(40 + x * 3);
    p[1] = static_cast<uint8_t>(70 + y * 2);
    p[2] = 180; p[3] = 255;
  }
  const auto original = source;
  rc::MosaicCommand cover;
  cover.brush = false;
  cover.bounds = {8, 6, 32, 26};
  cover.style = rc::MosaicStyle::Cover;
  cover.feather = 12.0f;
  cover.noiseSeed = 0;
  std::vector<rc::EditCommand> commands{cover};
  rc::ApplyMosaics(source, width, height, stride, commands);
  const auto at = [&](const std::vector<uint8_t>& image, int x, int y) {
    return image.data() + static_cast<size_t>(y * stride + x * 4);
  };
  // Cover is a solid opaque black fill even when a nonzero feather is carried
  // by the command; the outside remains byte-for-byte untouched.
  for (const auto [x, y] : {std::pair{8, 16}, std::pair{12, 10}, std::pair{31, 25}}) {
    const uint8_t* p = at(source, x, y);
    CHECK(p[0] == 0 && p[1] == 0 && p[2] == 0 && p[3] == 255);
  }
  CHECK(std::equal(at(source, 2, 2), at(source, 2, 2) + 4, at(original, 2, 2)));

  // A continuous brush path covers its joins, not just the sampled points.
  rc::MosaicCommand brush = cover;
  brush.brush = true; brush.bounds = {}; brush.points = {{8, 16}, {16, 16}, {24, 16}};
  brush.brushSize = 10.0f; brush.feather = 0.0f;
  std::vector<rc::EditCommand> brushCommands{brush};
  auto brushed = original;
  rc::ApplyMosaics(brushed, width, height, stride, brushCommands);
  CHECK(at(brushed, 12, 16)[0] == 0 && at(brushed, 20, 16)[1] == 0);
  CHECK(std::equal(at(brushed, 2, 2), at(brushed, 2, 2) + 4, at(original, 2, 2)));

  // Noise is deterministic per command seed, while a different seed changes
  // the covered pixels.  Seed zero explicitly selects the exact base filter.
  rc::MosaicCommand noisy = cover;
  noisy.style = rc::MosaicStyle::Pixel; noisy.feather = 0.0f; noisy.noiseSeed = 1234;
  std::vector<rc::EditCommand> noisyCommands{noisy};
  auto first = original, second = original, different = original;
  rc::ApplyMosaics(first, width, height, stride, noisyCommands);
  rc::ApplyMosaics(second, width, height, stride, noisyCommands);
  noisy.noiseSeed = 5678; noisyCommands[0] = noisy;
  rc::ApplyMosaics(different, width, height, stride, noisyCommands);
  CHECK(first == second);
  CHECK(first != different);
  // Perturbation happens before tiling: every covered pixel in one tile still
  // receives the same pixelated color, while a different seed changes it.
  CHECK(std::equal(at(first, 10, 10), at(first, 10, 10) + 4, at(first, 11, 11)));
  CHECK(!std::equal(at(first, 10, 10), at(first, 10, 10) + 4, at(different, 10, 10)));
  CHECK(std::equal(at(different, 2, 2), at(different, 2, 2) + 4, at(original, 2, 2)));

  // Noise before blur remains spatially smooth on a flat source, and stays
  // isolated to the selected rectangle for every seed.
  auto flat = original;
  for (size_t i = 0; i < flat.size(); i += 4) {
    flat[i] = flat[i + 1] = flat[i + 2] = 120; flat[i + 3] = 255;
  }
  rc::MosaicCommand blurred = cover;
  blurred.style = rc::MosaicStyle::Blur; blurred.feather = 0.0f;
  blurred.blurRadius = 4.0f; blurred.noiseSeed = 2468;
  std::vector<rc::EditCommand> blurredCommands{blurred};
  auto smoothA = flat, smoothB = flat;
  rc::ApplyMosaics(smoothA, width, height, stride, blurredCommands);
  blurred.noiseSeed = 1357; blurredCommands[0] = blurred;
  rc::ApplyMosaics(smoothB, width, height, stride, blurredCommands);
  CHECK(smoothA != flat && smoothA != smoothB);
  int smoothDelta = 0;
  int smoothPairs = 0;
  for (int y = 16; y < 24; ++y) for (int x = 16; x < 23; ++x) {
    smoothDelta += std::abs(static_cast<int>(at(smoothA, x, y)[0]) -
                            static_cast<int>(at(smoothA, x + 1, y)[0]));
    ++smoothPairs;
  }
  CHECK(smoothPairs > 0 && smoothDelta / smoothPairs <= 2);
  CHECK(std::equal(at(smoothA, 2, 2), at(smoothA, 2, 2) + 4, at(flat, 2, 2)));

  // A diagonal brush has rounded caps and an approximately one-pixel
  // antialiased fringe while its interior remains opaque black.
  rc::MosaicCommand diagonal = cover;
  diagonal.brush = true; diagonal.bounds = {}; diagonal.points = {{12, 10}, {24, 22}};
  diagonal.brushSize = 8.0f; diagonal.feather = 0.0f; diagonal.noiseSeed = 0;
  std::vector<rc::EditCommand> diagonalCommands{diagonal};
  auto diagonalImage = original;
  rc::ApplyMosaics(diagonalImage, width, height, stride, diagonalCommands);
  CHECK(at(diagonalImage, 16, 14)[0] == 0 && at(diagonalImage, 16, 14)[1] == 0 &&
        at(diagonalImage, 16, 14)[2] == 0 && at(diagonalImage, 16, 14)[3] == 255);
  for (int channel = 0; channel < 3; ++channel) {
    CHECK(at(diagonalImage, 7, 10)[channel] > 0);
    CHECK(at(diagonalImage, 7, 10)[channel] < at(original, 7, 10)[channel]);
    CHECK(at(diagonalImage, 14, 18)[channel] > 0);
    CHECK(at(diagonalImage, 14, 18)[channel] < at(original, 14, 18)[channel]);
  }
  CHECK(std::equal(at(diagonalImage, 2, 2), at(diagonalImage, 2, 2) + 4,
                   at(original, 2, 2)));
}

void TestUnitDetection() {
  constexpr int width = 480, height = 320, stride = width * 4;
  std::vector<uint8_t> image(static_cast<size_t>(stride * height), 245);
  for (int y = 50; y <= 250; ++y) for (int x = 80; x <= 400; ++x) {
    uint8_t* p = image.data() + y * stride + x * 4;
    const bool border = x == 80 || x == 400 || y == 50 || y == 250;
    p[0] = p[1] = p[2] = border ? 10 : 220; p[3] = 255;
  }
  rc::UnitDetector detector;
  const auto candidates = detector.Detect(image, width, height, stride);
  CHECK(!candidates.empty());
  const auto chain = detector.CandidatesAt(candidates, {200, 150});
  CHECK(!chain.empty());
  bool containsPanel = false;
  for (size_t index : chain) {
    const RECT r = candidates[index].bounds;
    if (r.left <= 90 && r.right >= 390 && r.top <= 60 && r.bottom >= 240) containsPanel = true;
  }
  CHECK(containsPanel);
}

void TestUnitDetectionRejectsFalseGrid() {
  constexpr int width = 480, height = 320, stride = width * 4;
  std::vector<uint8_t> image(static_cast<size_t>(stride * height), 245);
  const auto drawRect = [&](int left, int top, int right, int bottom) {
    for (int y = top; y <= bottom; ++y) for (int x = left; x <= right; ++x) {
      if (x != left && x != right && y != top && y != bottom) continue;
      uint8_t* pixel = image.data() + static_cast<size_t>(y * stride + x * 4);
      pixel[0] = pixel[1] = pixel[2] = 10; pixel[3] = 255;
    }
  };
  drawRect(40, 40, 220, 180);
  drawRect(250, 30, 300, 80);
  // A short separator/text-like mark must not split the surrounding panel.
  for (int x = 50; x <= 210; ++x) {
    uint8_t* pixel = image.data() + static_cast<size_t>(110 * stride + x * 4);
    pixel[0] = pixel[1] = pixel[2] = 10;
  }

  rc::UnitDetector detector;
  const auto candidates = detector.Detect(image, width, height, stride);
  const auto chain = detector.CandidatesAt(candidates, {190, 150});
  CHECK(!chain.empty());
  const RECT selected = candidates[chain.front()].bounds;
  CHECK(selected.left >= 37 && selected.top >= 37);
  CHECK(selected.left <= 45 && selected.top <= 45);
  CHECK(selected.right >= 215 && selected.bottom >= 175);
  const auto smallChain = detector.CandidatesAt(candidates, {275, 55});
  CHECK(!smallChain.empty());
  const RECT smallSelected = candidates[smallChain.front()].bounds;
  CHECK(smallSelected.left <= 255 && smallSelected.top <= 35);
  CHECK(smallSelected.right >= 295 && smallSelected.bottom >= 75);
}

void TestUnitDetectionAsymmetricGridOuterBounds() {
  constexpr int width = 520, height = 360, stride = width * 4;
  std::vector<uint8_t> image(static_cast<size_t>(stride * height), 242);
  const auto darken = [&](int x, int y) {
    uint8_t* pixel = image.data() + static_cast<size_t>(y * stride + x * 4);
    pixel[0] = pixel[1] = pixel[2] = 30; pixel[3] = 255;
  };
  for (int x = 40; x <= 460; ++x) {
    for (int y : {35, 120, 205, 300}) darken(x, y);
  }
  for (int y = 35; y <= 300; ++y) {
    for (int x : {40, 180, 320, 460}) darken(x, y);
  }
  rc::UnitDetector detector;
  const auto candidates = detector.Detect(image, width, height, stride);
  const auto chain = detector.CandidatesAt(candidates, {100, 80});
  CHECK(!chain.empty());
  if (!chain.empty()) {
    const RECT cell = candidates[chain.front()].bounds;
    CHECK(std::abs(cell.left - 40) <= 2 && std::abs(cell.right - 180) <= 2);
    CHECK(std::abs(cell.top - 35) <= 2 && std::abs(cell.bottom - 120) <= 2);
  }
  CHECK(std::any_of(chain.begin(), chain.end(), [&](size_t index) {
    const RECT& r = candidates[index].bounds;
    return r.left <= 45 && r.top <= 40 && r.right >= 455 && r.bottom >= 295;
  }));
}

void TestUnitDetectionEllipse() {
  constexpr int width = 520, height = 360, stride = width * 4;
  std::vector<uint8_t> image(static_cast<size_t>(stride * height), 245);
  const auto drawFilledEllipse = [&](int centerX, int centerY, int radiusX, int radiusY) {
    for (int y = centerY - radiusY; y <= centerY + radiusY; ++y) {
      for (int x = centerX - radiusX; x <= centerX + radiusX; ++x) {
        const float dx = static_cast<float>(x - centerX) / radiusX;
        const float dy = static_cast<float>(y - centerY) / radiusY;
        if (dx * dx + dy * dy > 1.0f) continue;
        uint8_t* pixel = image.data() + static_cast<size_t>(y * stride + x * 4);
        pixel[0] = pixel[1] = pixel[2] = 24; pixel[3] = 255;
      }
    }
  };
  drawFilledEllipse(130, 110, 54, 54);
  drawFilledEllipse(350, 210, 62, 88);
  drawFilledEllipse(475, 55, 12, 12);

  rc::UnitDetector detector;
  const auto candidates = detector.Detect(image, width, height, stride);
  const auto circleChain = detector.CandidatesAt(candidates, {130, 110});
  const auto ellipseChain = detector.CandidatesAt(candidates, {350, 210});
  const auto iconChain = detector.CandidatesAt(candidates, {475, 55});
  CHECK(!circleChain.empty());
  CHECK(!ellipseChain.empty());
  CHECK(!iconChain.empty());
  const RECT circle = candidates[circleChain.front()].bounds;
  const RECT ellipse = candidates[ellipseChain.front()].bounds;
  CHECK(circle.left <= 80 && circle.top <= 60 && circle.right >= 180 && circle.bottom >= 160);
  CHECK(ellipse.left <= 292 && ellipse.top <= 126 && ellipse.right >= 408 && ellipse.bottom >= 294);
  const RECT icon = candidates[iconChain.front()].bounds;
  CHECK(icon.left <= 465 && icon.top <= 45 && icon.right >= 485 && icon.bottom >= 65);
}

void TestUnitDetectionRoundedRectangles() {
  constexpr int width = 560, height = 340, stride = width * 4;
  std::vector<uint8_t> image(static_cast<size_t>(stride * height), 112);
  for (size_t i = 3; i < image.size(); i += 4) image[i] = 255;
  const auto drawRoundedRect = [&](int left, int top, int right, int bottom, int radius,
                                   uint8_t luma) {
    for (int y = top; y <= bottom; ++y) {
      for (int x = left; x <= right; ++x) {
        const int nearestX = std::clamp(x, left + radius, right - radius);
        const int nearestY = std::clamp(y, top + radius, bottom - radius);
        const int dx = x - nearestX, dy = y - nearestY;
        if (dx * dx + dy * dy > radius * radius) continue;
        uint8_t* pixel = image.data() + static_cast<size_t>(y * stride + x * 4);
        pixel[0] = pixel[1] = pixel[2] = luma;
      }
    }
  };
  // Ten luma levels model subtle dark-theme cards that the old threshold missed.
  drawRoundedRect(45, 40, 255, 165, 24, 122);
  drawRoundedRect(340, 205, 440, 275, 18, 126);

  rc::UnitDetector detector;
  const auto candidates = detector.Detect(image, width, height, stride);
  const auto largeChain = detector.CandidatesAt(candidates, {150, 100});
  const auto smallChain = detector.CandidatesAt(candidates, {390, 240});
  CHECK(!largeChain.empty());
  CHECK(!smallChain.empty());
  const RECT large = candidates[largeChain.front()].bounds;
  const RECT smallRect = candidates[smallChain.front()].bounds;
  CHECK(large.left <= 50 && large.top <= 45 && large.right >= 250 && large.bottom >= 160);
  CHECK(smallRect.left <= 345 && smallRect.top <= 210 &&
        smallRect.right >= 435 && smallRect.bottom >= 270);
}

void TestUnitDetectionColorAndHighResolution() {
  constexpr int width = 2400, height = 1400, stride = width * 4;
  std::vector<uint8_t> image(static_cast<size_t>(stride * height));
  for (size_t i = 0; i < image.size(); i += 4) {
    image[i] = image[i + 1] = image[i + 2] = 112; image[i + 3] = 255;
  }
  const auto drawRoundedColor = [&](int left, int top, int right, int bottom, int radius,
                                    std::array<uint8_t, 3> bgr) {
    for (int y = top; y <= bottom; ++y) {
      for (int x = left; x <= right; ++x) {
        const int nearestX = std::clamp(x, left + radius, right - radius);
        const int nearestY = std::clamp(y, top + radius, bottom - radius);
        const int dx = x - nearestX, dy = y - nearestY;
        if (dx * dx + dy * dy > radius * radius) continue;
        uint8_t* pixel = image.data() + static_cast<size_t>(y * stride + x * 4);
        pixel[0] = bgr[0]; pixel[1] = bgr[1]; pixel[2] = bgr[2];
      }
    }
  };
  // Nearly identical grayscale luminance but clear RGB separation.
  drawRoundedColor(1800, 1000, 1860, 1034, 8, {132, 102, 124});
  rc::UnitDetector detector;
  const auto candidates = detector.Detect(image, width, height, stride);
  const auto chain = detector.CandidatesAt(candidates, {1830, 1017});
  CHECK(!chain.empty());
  const RECT selected = candidates[chain.front()].bounds;
  CHECK(selected.left <= 1805 && selected.top <= 1005);
  CHECK(selected.right >= 1855 && selected.bottom >= 1029);
}

void TestUnitDetectionRealSettingsUi() {
  const auto imagePath = std::filesystem::path(__FILE__).parent_path().parent_path() /
                         L"assets" / L"feature-settings.png";
  std::vector<uint8_t> image;
  int width = 0, height = 0;
  CHECK(LoadBgra(imagePath, image, width, height));
  if (image.empty()) return;
  rc::UnitDetector detector;
  const auto candidates = detector.Detect(image, width, height, width * 4);
  const auto hasBounds = [&](int left, int top, int right, int bottom, int tolerance) {
    return std::any_of(candidates.begin(), candidates.end(), [&](const rc::UnitCandidate& candidate) {
      const RECT& r = candidate.bounds;
      return std::abs(r.left - left) <= tolerance && std::abs(r.top - top) <= tolerance &&
             std::abs(r.right - right) <= tolerance && std::abs(r.bottom - bottom) <= tolerance;
    });
  };
  CHECK(hasBounds(8, 45, 614, 187, 4));
  CHECK(hasBounds(8, 193, 308, 341, 8));
  CHECK(hasBounds(312, 193, 614, 341, 4));
  CHECK(hasBounds(8, 347, 614, 427, 4));
}

void TestUiaCandidateNormalization() {
  const RECT virtualBounds{-100, -50, 900, 650};
  const POINT point{50, 50};
  const std::array<RECT, 5> bounds{{
      {-50, -20, 500, 400},
      {20, 30, 120, 90},
      {20, 30, 120, 90},
      {400, 400, 500, 500},
      {48, 48, 52, 52},
  }};
  const auto candidates = rc::UiaDetector::NormalizeCandidates(bounds, point, virtualBounds);
  CHECK(candidates.size() == 2);
  if (candidates.size() != 2) return;
  CHECK(candidates[0].bounds.left == 120);
  CHECK(candidates[0].bounds.top == 80);
  CHECK(candidates[0].bounds.right == 220);
  CHECK(candidates[0].bounds.bottom == 140);
  CHECK(candidates[0].parent == 1);
  CHECK(candidates[1].bounds.left == 50);
  CHECK(candidates[1].bounds.top == 30);
}

void TestCoordinatesAndHdrIntersection() {
  rc::DesktopSnapshot snapshot;
  snapshot.virtualBounds = {-100, -50, 100, 50};
  snapshot.width = 200;
  snapshot.height = 100;
  snapshot.bgraStride = snapshot.width * 4;
  snapshot.bgra.resize(static_cast<size_t>(snapshot.bgraStride * snapshot.height), 255);
  snapshot.hdrRgba.resize(static_cast<size_t>(snapshot.width * snapshot.height * 4), rc::FloatToHalf(1.0f));
  snapshot.hasHdr = true;
  snapshot.hdrRegions.push_back({0, -50, 100, 50});
  for (int y = 0; y < snapshot.height; ++y) {
    for (int x = 0; x < snapshot.width; ++x) {
      uint8_t* pixel = snapshot.bgra.data() + static_cast<size_t>(y * snapshot.bgraStride + x * 4);
      pixel[0] = static_cast<uint8_t>(x); pixel[1] = static_cast<uint8_t>(y); pixel[2] = 20; pixel[3] = 255;
    }
  }
  rc::EditorDocument document;
  rc::AppConfig config;
  rc::ImageExporter exporter;
  rc::RenderedImage image;
  std::wstring error;
  const bool renderedSdr = exporter.Render(snapshot, {-80, -30, -20, 20}, document, config, image, error);
  if (!renderedSdr) std::cerr << "SDR render error: " << rc::ToUtf8(error) << '\n';
  CHECK(renderedSdr);
  CHECK(image.width == 60 && image.height == 50);
  CHECK(!image.hasHdr);
  CHECK(image.bgra[0] == 20 && image.bgra[1] == 20 && image.bgra[2] == 20 && image.bgra[3] == 255);
  error.clear();
  const bool renderedHdr = exporter.Render(snapshot, {-20, -30, 20, 20}, document, config, image, error);
  if (!renderedHdr) std::cerr << "HDR render error: " << rc::ToUtf8(error) << '\n';
  CHECK(renderedHdr);
  CHECK(image.hasHdr);
}

void TestHdrCoverBlackout() {
  constexpr int width = 16, height = 16;
  rc::DesktopSnapshot snapshot;
  snapshot.virtualBounds = {0, 0, width, height};
  snapshot.width = width; snapshot.height = height; snapshot.bgraStride = width * 4;
  snapshot.bgra.resize(static_cast<size_t>(snapshot.bgraStride * height), 0);
  for (size_t i = 3; i < snapshot.bgra.size(); i += 4) snapshot.bgra[i] = 255;
  snapshot.hdrRgba.resize(static_cast<size_t>(width * height * 4), rc::FloatToHalf(2.0f));
  snapshot.hasHdr = true;
  snapshot.hdrRegions.push_back(snapshot.virtualBounds);

  rc::MosaicCommand cover;
  cover.brush = false;
  cover.bounds = {4, 4, 12, 12};
  cover.style = rc::MosaicStyle::Cover;
  cover.feather = 9.0f;
  cover.noiseSeed = 0;
  rc::EditorDocument document;
  document.Add(cover);
  rc::ImageExporter exporter;
  rc::RenderedImage rendered;
  std::wstring error;
  CHECK(exporter.Render(snapshot, snapshot.virtualBounds, document, rc::AppConfig{},
                        rendered, error));
  CHECK(rendered.hasHdr);
  const auto hdrAt = [&](int x, int y, int channel) {
    return rc::HalfToFloat(rendered.hdrRgba[(static_cast<size_t>(y) * width + x) * 4 + channel]);
  };
  for (int channel = 0; channel < 3; ++channel) {
    CHECK(hdrAt(8, 8, channel) == 0.0f);
    CHECK(hdrAt(4, 8, channel) == 0.0f);
    CHECK(hdrAt(2, 2, channel) == 2.0f);
  }
}

void TestJpegColorLayout() {
  wchar_t tempRoot[MAX_PATH]{};
  GetTempPathW(MAX_PATH, tempRoot);
  const auto directory = std::filesystem::path(tempRoot) /
      (L"RC-ScreenShot-jpeg-test-" + std::to_wstring(GetCurrentProcessId()));
  std::filesystem::create_directories(directory);
  rc::ScopeExit cleanup{[&] { std::error_code ignored; std::filesystem::remove_all(directory, ignored); }};
  rc::RenderedImage source;
  source.width = 16; source.height = 16; source.stride = 16 * 4;
  source.bgra.resize(static_cast<size_t>(source.stride * source.height));
  for (size_t i = 0; i < source.bgra.size(); i += 4) {
    source.bgra[i] = 12; source.bgra[i + 1] = 72; source.bgra[i + 2] = 198; source.bgra[i + 3] = 255;
  }
  rc::ImageExporter exporter;
  std::filesystem::path saved;
  std::wstring error;
  CHECK(exporter.Save(source, directory, L"color.jpg", 100, saved, error));
  rc::ComPtr<IWICImagingFactory> factory;
  CHECK(SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_PPV_ARGS(&factory))));
  rc::ComPtr<IWICBitmapDecoder> decoder;
  CHECK(SUCCEEDED(factory->CreateDecoderFromFilename(saved.c_str(), nullptr, GENERIC_READ,
                                                     WICDecodeMetadataCacheOnLoad, &decoder)));
  rc::ComPtr<IWICBitmapFrameDecode> frame;
  CHECK(SUCCEEDED(decoder->GetFrame(0, &frame)));
  rc::ComPtr<IWICFormatConverter> converter;
  CHECK(SUCCEEDED(factory->CreateFormatConverter(&converter)));
  CHECK(SUCCEEDED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA,
                                        WICBitmapDitherTypeNone, nullptr, 0,
                                        WICBitmapPaletteTypeCustom)));
  WICRect pixelRect{8, 8, 1, 1};
  uint8_t pixel[4]{};
  CHECK(SUCCEEDED(converter->CopyPixels(&pixelRect, 4, 4, pixel)));
  CHECK(std::abs(static_cast<int>(pixel[0]) - 12) < 8);
  CHECK(std::abs(static_cast<int>(pixel[1]) - 72) < 8);
  CHECK(std::abs(static_cast<int>(pixel[2]) - 198) < 8);
}

void TestFilenameAndHalfFloat() {
  SYSTEMTIME time{};
  time.wYear = 2026; time.wMonth = 8; time.wDay = 10;
  time.wHour = 9; time.wMinute = 7; time.wSecond = 5; time.wMilliseconds = 42;
  CHECK(rc::ImageExporter::MakeFilename(L"RC_yyyyMMdd_HHmmss_fff.jpg", time) ==
        L"RC_20260810_090705_042.jpg");
  for (float value : {0.0f, 0.5f, 1.0f, 4.0f, 16.0f}) {
    CHECK(std::abs(rc::HalfToFloat(rc::FloatToHalf(value)) - value) < 0.01f);
  }
}

// ---------------------------------------------------------------------------
// Content-based scroll stitching.
// ---------------------------------------------------------------------------

// Deterministic synthetic page: content row `row` has a unique colour, so a
// shifted frame has exactly one correct alignment.  A non-zero `period` makes
// the page repeat every `period` rows (a feed, a chat list) so several offsets
// match equally well.  `panelWidth` paints a fixed right-hand sidebar that is
// byte-identical in every frame of the capture.
std::vector<uint8_t> MakeRows(int firstRow, int rowCount, int width, int stride,
                              int period = 0, int panelWidth = 0) {
  std::vector<uint8_t> buffer(static_cast<size_t>(stride) * rowCount, 0);
  for (int y = 0; y < rowCount; ++y) {
    const int row = firstRow + y;
    const int key = period > 0 ? row % period : row;
    for (int x = 0; x < width; ++x) {
      uint8_t* px = buffer.data() + static_cast<size_t>(y) * stride + x * 4;
      px[0] = static_cast<uint8_t>((key * 7 + x * 3) % 251);
      px[1] = static_cast<uint8_t>((key * 13 + x) % 251);
      px[2] = static_cast<uint8_t>((key * 29 + 2 * x) % 251);
      px[3] = 255;
    }
  }
  for (int y = 0; y < rowCount; ++y) {
    for (int x = std::max(0, width - panelWidth); x < width; ++x) {
      uint8_t* px = buffer.data() + static_cast<size_t>(y) * stride + x * 4;
      px[0] = 200; px[1] = 90; px[2] = 40; px[3] = 255;
    }
  }
  return buffer;
}

std::vector<uint8_t> MakeColumns(int firstColumn, int columnCount, int height, int stride) {
  std::vector<uint8_t> buffer(static_cast<size_t>(stride) * height, 0);
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < columnCount; ++x) {
      uint8_t* px = buffer.data() + static_cast<size_t>(y) * stride + x * 4;
      const int column = firstColumn + x;
      px[0] = static_cast<uint8_t>((column * 11) % 251);
      px[1] = static_cast<uint8_t>((column * 17 + y) % 251);
      px[2] = static_cast<uint8_t>((column * 23 + 3 * y) % 251);
      px[3] = 255;
    }
  }
  return buffer;
}

rc::CroppedImage ScrollRows(int firstRow, int width = 128, int height = 120,
                            bool fixedChrome = false, bool floatingButton = false,
                            int period = 0) {
  rc::CroppedImage image{width, height, width * 4,
                         MakeRows(firstRow, height, width, width * 4, period)};
  if (fixedChrome) {
    for (int y = 0; y < height; ++y) {
      if (y >= 8 && y < height - 8) continue;
      for (int x = 0; x < width; ++x) {
        auto* p = image.bgra.data() + static_cast<size_t>(y * image.stride + x * 4);
        p[0] = y < 8 ? 20 : 30; p[1] = y < 8 ? 60 : 70;
        p[2] = static_cast<uint8_t>(x * 3); p[3] = 255;
      }
    }
  }
  if (floatingButton) {
    for (int y = 45; y < 57; ++y) for (int x = 99; x < 115; ++x) {
      auto* p = image.bgra.data() + static_cast<size_t>(y * image.stride + x * 4);
      p[0] = 10; p[1] = 240; p[2] = 20; p[3] = 255;
    }
  }
  return image;
}

rc::CroppedImage ScrollColumns(int firstColumn, int width = 96, int height = 80) {
  return {width, height, width * 4, MakeColumns(firstColumn, width, height, width * 4)};
}

void CheckScrollPixels(const rc::CroppedImage& actual, const rc::CroppedImage& expected) {
  CHECK(actual.width == expected.width);
  CHECK(actual.height == expected.height);
  if (actual.width != expected.width || actual.height != expected.height ||
      actual.stride < actual.width * 4 || actual.bgra.size() <
          static_cast<size_t>(actual.stride) * actual.height) return;
  for (int y = 0; y < actual.height; ++y)
    CHECK(std::equal(expected.bgra.begin() + static_cast<size_t>(y * expected.stride),
                     expected.bgra.begin() + static_cast<size_t>(y * expected.stride + expected.width * 4),
                     actual.bgra.begin() + static_cast<size_t>(y * actual.stride)));
}

void TestStitchScrollFrames() {
  const rc::ScrollHint noHint;
  // Three overlapping captures expose every pixel hidden by the fixed button
  // in at least one other frame. Header and footer each appear exactly once.
  const auto first = ScrollRows(0, 128, 120, true, true);
  const auto second = ScrollRows(24, 128, 120, true, true);
  const auto third = ScrollRows(48, 128, 120, true, true);
  auto stitched = first;
  CHECK(rc::StitchScrollFrame(stitched, first, second, rc::ScrollDirection::Down,
                              noHint, 1000).confident);
  CHECK(rc::StitchScrollFrame(stitched, second, third, rc::ScrollDirection::Down,
                              noHint, 1000).confident);
  auto expected = ScrollRows(0, 128, 168, false, false);
  // The synthetic page scrolls only between its fixed top and bottom bars.
  std::copy(first.bgra.begin(), first.bgra.begin() + 8 * first.stride, expected.bgra.begin());
  std::copy(third.bgra.end() - 8 * third.stride, third.bgra.end(),
            expected.bgra.end() - 8 * expected.stride);
  CheckScrollPixels(stitched, expected);

  const auto upOriginal = ScrollRows(48);
  auto up = upOriginal;
  const auto upNext = ScrollRows(24);
  const auto upFirst = ScrollRows(0);
  CHECK(rc::StitchScrollFrame(up, upOriginal, upNext, rc::ScrollDirection::Up,
                              noHint, 1000).confident);
  CHECK(rc::StitchScrollFrame(up, upNext, upFirst, rc::ScrollDirection::Up,
                              noHint, 1000).confident);
  CheckScrollPixels(up, ScrollRows(0, 128, 168));

  const auto rightOriginal = ScrollColumns(0);
  auto right = rightOriginal;
  const auto rightNext = ScrollColumns(24);
  const auto rightLast = ScrollColumns(48);
  CHECK(rc::StitchScrollFrame(right, rightOriginal, rightNext, rc::ScrollDirection::Right,
                              noHint, 1000).confident);
  CHECK(rc::StitchScrollFrame(right, rightNext, rightLast, rc::ScrollDirection::Right,
                              noHint, 1000).confident);
  CheckScrollPixels(right, ScrollColumns(0, 144));
}

void TestStitchScrollRejectsUncertainFrames() {
  const auto first = ScrollRows(0);
  auto image = first;
  const auto reject = [&](const rc::CroppedImage& frame, rc::ScrollDirection direction) {
    const auto before = image;
    CHECK(!rc::StitchScrollFrame(image, first, frame, direction, {}, 1000).confident);
    CheckScrollPixels(image, before);
  };
  reject(first, rc::ScrollDirection::Down);
  auto animation = first;
  for (int y = 42; y < 48; ++y) for (int x = 5; x < 15; ++x)
    animation.bgra[static_cast<size_t>(y * animation.stride + x * 4)] ^= 0x40;
  reject(animation, rc::ScrollDirection::Down);
  reject(ScrollRows(-24), rc::ScrollDirection::Down);
  reject(ScrollRows(200), rc::ScrollDirection::Down);
  const auto repeatedOriginal = ScrollRows(0, 128, 120, false, false, 20);
  auto repeated = repeatedOriginal;
  const auto repeatedNext = ScrollRows(30, 128, 120, false, false, 20);
  CHECK(!rc::StitchScrollFrame(repeated, repeatedOriginal, repeatedNext,
                               rc::ScrollDirection::Down, {}, 1000).confident);
  CheckScrollPixels(repeated, ScrollRows(0, 128, 120, false, false, 20));
}

rc::CroppedImage SparsePage(int firstRow, bool animate = false, bool floating = false) {
  constexpr int width = 192, height = 120;
  rc::CroppedImage frame{width, height, width * 4,
                         std::vector<uint8_t>(static_cast<size_t>(width * height * 4), 255)};
  for (int y = 0; y < height; ++y) {
    const int documentY = firstRow + y;
    for (int x = 0; x < width; ++x) {
      auto* p = frame.bgra.data() + static_cast<size_t>(y * frame.stride + x * 4);
      if (x >= 64) {
        p[0] = 216; p[1] = 220; p[2] = 225;
      } else if (documentY % 11 < 2 && x >= 5 && x < 40 + documentY % 17) {
        p[0] = static_cast<uint8_t>(35 + documentY % 37);
        p[1] = static_cast<uint8_t>(45 + documentY % 23);
        p[2] = static_cast<uint8_t>(55 + documentY % 31);
      }
    }
  }
  if (animate) for (int y = 20; y < 26; ++y) for (int x = 65; x < 75; ++x)
    frame.bgra[static_cast<size_t>(y * frame.stride + x * 4)] = 90;
  // A fixed control within the scrolling text column sometimes covers a text
  // stroke and sometimes white space. Adjacent frames reveal those pixels.
  if (floating) for (int y = 54; y < 70; ++y) for (int x = 42; x < 58; ++x) {
    auto* p = frame.bgra.data() + static_cast<size_t>(y * frame.stride + x * 4);
    p[0] = 35; p[1] = 115; p[2] = 220;
  }
  return frame;
}

void TestStitchSparsePageAndSmallFinalStep() {
  const auto first = SparsePage(0, false, true);
  const auto second = SparsePage(24, true, true);
  const auto third = SparsePage(36, false, true);
  const auto fourth = SparsePage(44, false, true);
  auto stitched = first;
  CHECK(rc::StitchScrollFrame(stitched, first, second, rc::ScrollDirection::Down,
                              {}, 1000).confident);
  CHECK(rc::StitchScrollFrame(stitched, second, third, rc::ScrollDirection::Down,
                              rc::ScrollHint{24}, 1000).confident);
  CHECK(rc::StitchScrollFrame(stitched, third, fourth, rc::ScrollDirection::Down,
                              rc::ScrollHint{12}, 1000).confident);
  CHECK(stitched.width == 192 && stitched.height == 164);
  if (stitched.width != 192 || stitched.height != 164) return;
  const auto expected = SparsePage(0);
  const auto expectedTail = SparsePage(120);
  for (int y = 0; y < stitched.height; ++y) {
    const auto& line = y < 120 ? expected : expectedTail;
    const int sourceY = y < 120 ? y : y - 120;
    // Check all pixels in the moving text column, including blank rows.
    const auto expectedRow = line.bgra.begin() + static_cast<size_t>(sourceY * line.stride);
    const auto actualRow = stitched.bgra.begin() + static_cast<size_t>(y * stitched.stride);
    const auto mismatch = std::mismatch(expectedRow, expectedRow + 64 * 4, actualRow);
    if (mismatch.first != expectedRow + 64 * 4) {
      const int x = static_cast<int>((mismatch.first - expectedRow) / 4);
      std::cerr << "SparsePage mismatch at (" << x << ',' << y << ") BGRA actual=";
      for (int c = 0; c < 4; ++c) std::cerr << ' ' << int(actualRow[x * 4 + c]);
      std::cerr << " expected=";
      for (int c = 0; c < 4; ++c) std::cerr << ' ' << int(expectedRow[x * 4 + c]);
      std::cerr << '\n';
    }
    CHECK(mismatch.first == expectedRow + 64 * 4);
  }
}

void TestScrollMatchDown() {
  constexpr int kWidth = 48;
  constexpr int kStride = kWidth * 4;
  constexpr int kAccHeight = 120;
  constexpr int kFrameHeight = 90;
  const std::vector<uint8_t> accumulated = MakeRows(0, kAccHeight, kWidth, kStride);
  // The viewport covered content rows [30, 120); scrolling 40 rows down moves
  // it to [70, 160), so 40 rows are new and 50 repeat the buffer tail.
  const std::vector<uint8_t> frame = MakeRows(70, kFrameHeight, kWidth, kStride);
  rc::ScrollHint hint;
  const rc::ScrollMatch match = rc::MatchScrollDown(accumulated.data(), kAccHeight, kStride,
                                                    frame.data(), kFrameHeight, kStride, kWidth,
                                                    hint);
  CHECK(match.confident);
  CHECK(match.shift == 40);
  CHECK(match.residual <= 2.0);
  CHECK(match.margin > 0.5);
  CHECK(!match.identical);
  // Unchanged viewport: the page did not move, so nothing may be appended --
  // and in particular no confident match may be reported for a duplicate band.
  const std::vector<uint8_t> still = MakeRows(30, kFrameHeight, kWidth, kStride);
  const rc::ScrollMatch idle = rc::MatchScrollDown(accumulated.data(), kAccHeight, kStride,
                                                   still.data(), kFrameHeight, kStride, kWidth,
                                                   hint);
  CHECK(idle.identical);
  CHECK(!idle.confident);
  // Scrolling further than one viewport leaves no overlap at all.
  const std::vector<uint8_t> jumped = MakeRows(200, kFrameHeight, kWidth, kStride);
  CHECK(!rc::MatchScrollDown(accumulated.data(), kAccHeight, kStride, jumped.data(),
                             kFrameHeight, kStride, kWidth, hint).confident);
  // A repaint or a blinking caret must not break the lock.
  std::vector<uint8_t> noisy = frame;
  for (size_t index = 0; index < noisy.size(); index += 97)
    noisy[index] = static_cast<uint8_t>(noisy[index] + 9);
  const rc::ScrollMatch noisyMatch = rc::MatchScrollDown(accumulated.data(), kAccHeight, kStride,
                                                         noisy.data(), kFrameHeight, kStride,
                                                         kWidth, hint);
  CHECK(noisyMatch.confident);
  CHECK(noisyMatch.shift == 40);
  // Invalid inputs stay silent instead of stitching garbage.
  CHECK(!rc::MatchScrollDown(nullptr, kAccHeight, kStride, frame.data(), kFrameHeight, kStride,
                             kWidth, hint).confident);
  CHECK(!rc::MatchScrollDown(accumulated.data(), 0, kStride, frame.data(), kFrameHeight, kStride,
                             kWidth, hint).confident);
  CHECK(!rc::MatchScrollDown(accumulated.data(), kAccHeight, kStride, frame.data(), kFrameHeight,
                             kStride, 0, hint).confident);
}

void TestScrollMatchUp() {
  constexpr int kWidth = 48;
  constexpr int kStride = kWidth * 4;
  constexpr int kAccHeight = 120;
  constexpr int kFrameHeight = 90;
  // The accumulated head starts at content row 40, so the viewport covered
  // [40, 130).  Scrolling up 30 rows reveals [10, 100): 30 rows are new and
  // the frame's 60-row tail continues the buffer head.
  const std::vector<uint8_t> accumulated = MakeRows(40, kAccHeight, kWidth, kStride);
  const std::vector<uint8_t> frame = MakeRows(10, kFrameHeight, kWidth, kStride);
  rc::ScrollHint hint;
  const rc::ScrollMatch match = rc::MatchScrollUp(accumulated.data(), kAccHeight, kStride,
                                                  frame.data(), kFrameHeight, kStride, kWidth,
                                                  hint);
  CHECK(match.confident);
  CHECK(match.shift == 30);
  CHECK(match.residual <= 2.0);
  const std::vector<uint8_t> still = MakeRows(40, kFrameHeight, kWidth, kStride);
  CHECK(rc::MatchScrollUp(accumulated.data(), kAccHeight, kStride, still.data(), kFrameHeight,
                          kStride, kWidth, hint).identical);
  CHECK(!rc::MatchScrollUp(nullptr, kAccHeight, kStride, frame.data(), kFrameHeight, kStride,
                           kWidth, hint).confident);
}

void TestScrollMatchRight() {
  constexpr int kHeight = 64;
  constexpr int kAccWidth = 120;
  constexpr int kAccStride = kAccWidth * 4;
  constexpr int kFrameWidth = 90;
  constexpr int kFrameStride = kFrameWidth * 4;
  // Accumulated covers content columns [30, 150); the viewport sat on its
  // trailing edge [60, 150).  Scrolling right 25 columns moves it to [85, 175).
  const std::vector<uint8_t> wide = MakeColumns(30, kAccWidth, kHeight, kAccStride);
  const std::vector<uint8_t> frame = MakeColumns(85, kFrameWidth, kHeight, kFrameStride);
  rc::ScrollHint hint;
  const rc::ScrollMatch match = rc::MatchScrollRight(wide.data(), kAccWidth, kAccStride,
                                                     frame.data(), kFrameWidth, kFrameStride,
                                                     kHeight, hint);
  CHECK(match.confident);
  CHECK(match.shift == 25);
  CHECK(match.residual <= 2.0);
  const std::vector<uint8_t> still = MakeColumns(60, kFrameWidth, kHeight, kFrameStride);
  CHECK(rc::MatchScrollRight(wide.data(), kAccWidth, kAccStride, still.data(), kFrameWidth,
                             kFrameStride, kHeight, hint).identical);
  CHECK(!rc::MatchScrollRight(wide.data(), 0, kAccStride, frame.data(), kFrameWidth,
                              kFrameStride, kHeight, hint).confident);
}

void TestScrollMatchRepetition() {
  // Rows repeat every 20 pixels, so offsets 10, 30, 50 ... all match equally
  // well.  Picking the wrong one duplicates a whole band -- the classic
  // "content repeats itself" long-screenshot bug.  The motion model decides.
  constexpr int kWidth = 64;
  constexpr int kStride = kWidth * 4;
  constexpr int kAccHeight = 200;
  constexpr int kFrameHeight = 100;
  constexpr int kPeriod = 20;
  const std::vector<uint8_t> accumulated =
      MakeRows(0, kAccHeight, kWidth, kStride, kPeriod);
  const std::vector<uint8_t> frame =
      MakeRows(kAccHeight - kFrameHeight + 30, kFrameHeight, kWidth, kStride, kPeriod);
  rc::ScrollHint hint;
  hint.priorShift = 30;
  const rc::ScrollMatch match = rc::MatchScrollDown(accumulated.data(), kAccHeight, kStride,
                                                    frame.data(), kFrameHeight, kStride, kWidth,
                                                    hint);
  CHECK(match.confident);
  CHECK(match.shift == 30);
  // The pixels alone really are ambiguous: the margin must say so instead of
  // pretending the match was unambiguous.
  CHECK(match.margin < 0.5);
}

void TestScrollMatchFixedPanel() {
  // A fixed sidebar occupies one of four voting segments and matches at every
  // offset.  Scoring takes the median across segments, so it is outvoted
  // instead of dragging the whole match to a wrong offset.
  constexpr int kWidth = 384;
  constexpr int kStride = kWidth * 4;
  constexpr int kAccHeight = 150;
  constexpr int kFrameHeight = 100;
  constexpr int kPanel = 96;
  const std::vector<uint8_t> accumulated =
      MakeRows(0, kAccHeight, kWidth, kStride, 0, kPanel);
  const std::vector<uint8_t> frame =
      MakeRows(kAccHeight - kFrameHeight + 40, kFrameHeight, kWidth, kStride, 0, kPanel);
  rc::ScrollHint hint;
  const rc::ScrollMatch match = rc::MatchScrollDown(accumulated.data(), kAccHeight, kStride,
                                                    frame.data(), kFrameHeight, kStride, kWidth,
                                                    hint);
  CHECK(match.confident);
  CHECK(match.shift == 40);
}

void TestScrollSettleProbe() {
  constexpr int kWidth = 768;
  constexpr int kHeight = 64;
  constexpr int kStride = kWidth * 4;
  const std::vector<uint8_t> base = MakeRows(0, kHeight, kWidth, kStride);
  CHECK(!rc::FramesDiffer(base.data(), kStride, base.data(), kStride, kWidth, kHeight));
  // Half the page is still moving: the capture has to wait for it.
  std::vector<uint8_t> half = base;
  for (int y = 0; y < kHeight; ++y)
    for (int x = 0; x < kWidth / 2; ++x)
      half[static_cast<size_t>(y) * kStride + static_cast<size_t>(x) * 4] ^= 0x40;
  CHECK(rc::FramesDiffer(base.data(), kStride, half.data(), kStride, kWidth, kHeight));
  // One animated panel out of eight: the median ignores it, so a page with a
  // video or an ad never holds the capture hostage.
  std::vector<uint8_t> panel = base;
  for (int y = 0; y < kHeight; ++y)
    for (int x = 0; x < 40; ++x)
      panel[static_cast<size_t>(y) * kStride + static_cast<size_t>(x) * 4] ^= 0x40;
  CHECK(!rc::FramesDiffer(base.data(), kStride, panel.data(), kStride, kWidth, kHeight));
  CHECK(!rc::FramesDiffer(nullptr, kStride, base.data(), kStride, kWidth, kHeight));
}

void TestScrollCrop() {
  constexpr int kWidth = 8;
  constexpr int kHeight = 6;
  constexpr int kStride = kWidth * 4;
  std::vector<uint8_t> pixels(static_cast<size_t>(kStride) * kHeight, 0);
  for (int y = 0; y < kHeight; ++y)
    for (int x = 0; x < kWidth; ++x)
      pixels[static_cast<size_t>(y) * kStride + static_cast<size_t>(x) * 4] =
          static_cast<uint8_t>(y * 16 + x);
  const rc::CroppedImage crop =
      rc::CropStitchedPixels(pixels.data(), kWidth, kHeight, kStride, 2, 1, 6, 4);
  CHECK(crop.width == 4);
  CHECK(crop.height == 3);
  CHECK(crop.stride == 16);
  CHECK(crop.bgra.size() == 48);
  CHECK(crop.bgra[0] == 1 * 16 + 2);
  CHECK(crop.bgra[16 + 4] == 2 * 16 + 3);
  // Out-of-bounds and empty requests clamp or stay empty.
  CHECK(rc::CropStitchedPixels(pixels.data(), kWidth, kHeight, kStride, -5, -5, 100, 100).width ==
        kWidth);
  CHECK(rc::CropStitchedPixels(pixels.data(), kWidth, kHeight, kStride, 5, 5, 5, 5).bgra.empty());
  CHECK(rc::CropStitchedPixels(nullptr, kWidth, kHeight, kStride, 0, 0, 4, 4).bgra.empty());
}

}  // namespace

int wmain() {
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  rc::ScopeExit uninitialize{[] { CoUninitialize(); }};
  TestHdrWhiteLevelAndHighlights();
  TestHotkeys();
  TestConfigRoundTrip();
  TestConfigDamagedFieldRecovery();
  TestEditorHistory();
  TestSubtitleEditCoordinates();
  TestBlankCaptureGuard();
  TestPenPressureCurve();
  TestPenSnapAndLineDensity();
  TestAnnotationGeometry();
  TestSubtitleCollector();
  TestSubtitleSeamsAndThickStrokes();
  TestRenderedSubtitleStressRegressions();
  TestTextRendering();
  TestExportUsesFrameAsShadow();
  TestMosaic();
  TestMosaicPreviewPatch();
  TestMosaicBlur();
  TestMosaicFeather();
  TestMosaicCoverAndNoise();
  TestUnitDetection();
  TestUnitDetectionRejectsFalseGrid();
  TestUnitDetectionAsymmetricGridOuterBounds();
  TestUnitDetectionEllipse();
  TestUnitDetectionRoundedRectangles();
  TestUnitDetectionColorAndHighResolution();
  TestUnitDetectionRealSettingsUi();
  TestUiaCandidateNormalization();
  TestCoordinatesAndHdrIntersection();
  TestHdrCoverBlackout();
  TestFilenameAndHalfFloat();
  TestJpegColorLayout();
  TestScrollMatchDown();
  TestScrollMatchUp();
  TestScrollMatchRight();
  TestScrollMatchRepetition();
  TestScrollMatchFixedPanel();
  TestScrollSettleProbe();
  TestScrollCrop();
  TestStitchScrollFrames();
  TestStitchScrollRejectsUncertainFrames();
  TestStitchSparsePageAndSmallFinalStep();
  if (failures) std::cerr << failures << " test(s) failed\n";
  else std::cout << "All RC-ScreenShot core tests passed\n";
  return failures ? 1 : 0;
}
