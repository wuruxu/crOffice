#include "crOffice/engine/metafile.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <vector>

#include "base/numerics/byte_conversions.h"
#include "base/strings/utf_string_conversions.h"
#include "skia/ext/font_utils.h"
#include "third_party/skia/include/core/SkFont.h"
#include "third_party/skia/include/core/SkImage.h"
#include "third_party/skia/include/core/SkFontMgr.h"
#include "third_party/skia/include/core/SkTypeface.h"
#include "third_party/skia/include/core/SkCanvas.h"
#include "third_party/skia/include/core/SkPaint.h"
#include "third_party/skia/include/core/SkPath.h"
#include "third_party/skia/include/core/SkPathBuilder.h"

namespace croffice {
namespace {

using Bytes = base::span<const uint8_t>;

// Callers check the complete record or point array before reading its fields.
uint16_t U16(Bytes b, size_t at) {
  return base::U16FromLittleEndian(b.subspan(at).first<2>());
}
int16_t I16(Bytes b, size_t at) {
  return base::I16FromLittleEndian(b.subspan(at).first<2>());
}
uint32_t U32(Bytes b, size_t at) {
  return base::U32FromLittleEndian(b.subspan(at).first<4>());
}
int32_t I32(Bytes b, size_t at) {
  return base::I32FromLittleEndian(b.subspan(at).first<4>());
}
SkColor Color(uint32_t ref) {
  return SkColorSetRGB(ref & 255, (ref >> 8) & 255, (ref >> 16) & 255);
}

struct Object {
  bool pen;
  bool visible;
  SkColor color;
  double width = 0;
  sk_sp<SkTypeface> face;
  int font_height = 0;
};

struct State {
  Object pen{true, true, SK_ColorBLACK};
  Object brush{false, true, SK_ColorWHITE};
  Object font{};
  SkColor text_color = SK_ColorBLACK;
  uint32_t text_align = 0;
  std::optional<SkPath> clip;
  SkPathFillType fill = SkPathFillType::kEvenOdd;
  double wx = 0, wy = 0, ww = 1, wh = 1;
  double vx = 0, vy = 0, vw = 1, vh = 1;
};

class Player {
 public:
  explicit Player(SkBitmap& bitmap)
      : canvas_(bitmap), width_(bitmap.width()), height_(bitmap.height()) {}

  bool Play(Bytes bytes) {
    bool wmf = bytes.size() >= 40 && U32(bytes, 0) == 0x9ac6cdd7;
    if (wmf) {
      if (U16(bytes, 24) != 9 || uint64_t{U32(bytes, 28)} * 2 != bytes.size() - 22)
        return false;
      state_.wx = I16(bytes, 6);
      state_.wy = I16(bytes, 8);
      state_.ww = I16(bytes, 10) - state_.wx;
      state_.wh = I16(bytes, 12) - state_.wy;
      if (!InitHandles(U16(bytes, 32))) return false;
      bytes = bytes.subspan<40>();
    } else {
      if (bytes.size() < 88 || U32(bytes, 0) != 1 || U32(bytes, 40) != 0x464d4520 ||
          U32(bytes, 48) != bytes.size() || !InitHandles(U16(bytes, 56))) return false;
      size_t header = U32(bytes, 4);
      if (header < 88 || header > bytes.size() || header % 4) return false;
      left_ = I32(bytes, 8);
      top_ = I32(bytes, 12);
      frame_width_ = I32(bytes, 16) - left_ + 1;
      frame_height_ = I32(bytes, 20) - top_ + 1;
      if (frame_width_ <= 0 || frame_height_ <= 0) return false;
      bytes = bytes.subspan(header);
    }
    const size_t header = wmf ? 6 : 8;
    for (size_t count = 0; count < 50000 && bytes.size() >= header; ++count) {
      uint64_t length = wmf ? uint64_t{U32(bytes, 0)} * 2 : U32(bytes, 4);
      if (length < header || length > bytes.size() || (!wmf && length % 4)) return false;
      auto record = bytes.first(static_cast<size_t>(length));
      bytes = bytes.subspan(record.size());
      uint32_t op = wmf ? U16(record, 4) : U32(record, 0);
      if (op == (wmf ? 0u : 14u)) return bytes.empty() && painted_;
      if (wmf ? !Wmf(op, record.subspan(header)) : !Emf(op, record.subspan(header))) return false;
    }
    return false;
  }

 private:
  bool InitHandles(size_t count) {
    if (count > 4096) return false;
    objects_.resize(count);
    return true;
  }

  bool Create(size_t slot, bool pen, uint32_t style, uint32_t color, double width) {
    if (slot >= objects_.size() || objects_[slot]) return false;
    if (style != 0 && style != (pen ? 5u : 1u)) return false;
    objects_[slot] = Object{pen, style == 0, Color(color), std::abs(width)};
    return true;
  }

  bool Select(uint32_t handle) {
    Object object{};
    if (handle & 0x80000000u) {
      unsigned stock = handle & 0x7fffffffu;
      if (stock == 10 || stock == 11 || stock == 12 || stock == 13 || stock == 14 || stock == 17) {
        state_.font = {};
        return true;
      }
      if (stock > 8) return false;
      constexpr SkColor colors[] = {SK_ColorWHITE, 0xffc0c0c0, 0xff808080,
          0xff404040, SK_ColorBLACK, SK_ColorTRANSPARENT, SK_ColorWHITE,
          SK_ColorBLACK, SK_ColorTRANSPARENT};
      object = {stock >= 6, stock != 5 && stock != 8, base::span(colors)[stock]};
    } else {
      if (handle >= objects_.size() || !objects_[handle]) return false;
      object = *objects_[handle];
    }
    if (object.font_height) state_.font = std::move(object);
    else (object.pen ? state_.pen : state_.brush) = std::move(object);
    return true;
  }

  bool Delete(size_t handle) {
    if (handle >= objects_.size() || !objects_[handle]) return false;
    objects_[handle].reset();
    return true;
  }

  bool FillMode(uint32_t mode) {
    state_.fill = mode == 1 ? SkPathFillType::kEvenOdd : SkPathFillType::kWinding;
    return mode == 1 || mode == 2;
  }

  // MS-EMF PolyPolygon16 supplies one point array and one count per contour.
  // Submit the contours together so the fill rule also applies to holes.
  bool Polygon(Bytes points, uint32_t total, Bytes counts = {}) {
    if (!total || total > points_left_ || total > points.size() / 4 ||
        !state_.ww || !state_.wh) return false;
    points_left_ -= total;
    const double sx = width_ * state_.vw / state_.ww / frame_width_;
    const double sy = height_ * state_.vh / state_.wh / frame_height_;
    const double ox = (state_.vx - left_) * width_ / frame_width_;
    const double oy = (state_.vy - top_) * height_ / frame_height_;
    SkPathBuilder path(state_.fill);
    uint32_t i = 0;
    size_t contours = counts.empty() ? 1 : counts.size() / 4;
    for (size_t c = 0; c < contours; ++c) {
      uint32_t n = counts.empty() ? total : U32(counts, 4 * c);
      if (!n || n > total - i) return false;
      for (uint32_t j = 0; j < n; ++j, ++i) {
        double x = ox + (I16(points, 4 * i) - state_.wx) * sx;
        double y = oy + (I16(points, 4 * i + 2) - state_.wy) * sy;
        if (std::abs(x) > 65536 || std::abs(y) > 65536) return false;
        if (j) path.lineTo(x, y);
        else path.moveTo(x, y);
      }
      path.close();
    }
    if (i != total) return false;
    auto shape = path.detach();
    auto bounds = shape.getBounds();
    const double stroke = state_.pen.visible ? state_.pen.width * std::abs(sx) : 0;
    if (stroke > 4096) return false;
    double cost = std::min<double>(width_, 2 + bounds.width() + stroke) *
                  std::min<double>(height_, 2 + bounds.height() + stroke);
    if (cost > pixels_left_) return false;
    pixels_left_ -= cost;
    SkPaint paint;
    paint.setAntiAlias(true);
    SkAutoCanvasRestore restore(&canvas_, true);
    if (state_.clip) canvas_.clipPath(*state_.clip);
    if (state_.brush.visible) {
      paint.setColor(state_.brush.color);
      canvas_.drawPath(shape, paint);
    }
    if (state_.pen.visible) {
      paint.setStyle(SkPaint::kStroke_Style);
      paint.setStrokeWidth(stroke);
      paint.setColor(state_.pen.color);
      canvas_.drawPath(shape, paint);
    }
    painted_ |= state_.brush.visible || state_.pen.visible;
    return true;
  }

  // META_STRETCHDIB stores a bottom-up or top-down DIB after the blit parameters.
  bool StretchDib(Bytes p) {
    if (p.size() < 62 || U32(p, 0) != 0x00cc0020 || U16(p, 4) != 0 ||
        U32(p, 22) != 40 || U16(p, 34) != 1 || U16(p, 36) != 24 ||
        U32(p, 38) != 0 || U32(p, 54) != 0) return false;
    const int width = I32(p, 26), signed_height = I32(p, 30);
    if (width <= 0 || !signed_height || std::abs(double(signed_height)) > 16384 || width > 16384) return false;
    const int height = std::abs(signed_height);
    const size_t stride = (width * 3 + 3) & ~3;
    if (size_t(height) > (p.size() - 62) / stride || double(width) * height > pixels_left_ ||
        int64_t(width) * height > 4 * 1024 * 1024) return false;
    const int sw = I16(p, 8), sh = I16(p, 6), sx = I16(p, 12), sy = I16(p, 10);
    if (sw <= 0 || sh <= 0 || sx < 0 || sy < 0 || sx + sw > width || sy + sh > height) return false;
    auto start = DevicePoint(I16(p, 20), I16(p, 18));
    auto end = DevicePoint(I16(p, 20) + I16(p, 16), I16(p, 18) + I16(p, 14));
    if (!start || !end || end->x() <= start->x() || end->y() <= start->y()) return false;
    SkBitmap bitmap;
    if (!bitmap.tryAllocN32Pixels(width, height, true)) return false;
    pixels_left_ -= double(width) * height;
    for (int y = 0; y < height; ++y) {
      const size_t row = 62 + (signed_height > 0 ? height - 1 - y : y) * stride;
      for (int x = 0; x < width; ++x) {
        const size_t pos = row + 3 * x;
        *bitmap.getAddr32(x, y) = SkPreMultiplyColor(SkColorSetRGB(p[pos + 2], p[pos + 1], p[pos]));
      }
    }
    bitmap.setImmutable();
    auto image = bitmap.asImage();
    if (!image) return false;
    const auto src = SkRect::MakeXYWH(sx, signed_height > 0 ? height - sy - sh : sy, sw, sh);
    canvas_.drawImageRect(image, src, SkRect::MakeLTRB(start->x(), start->y(), end->x(), end->y()),
                          SkSamplingOptions(SkFilterMode::kLinear), nullptr, SkCanvas::kStrict_SrcRectConstraint);
    painted_ = true;
    return true;
  }

  bool Wmf(uint32_t op, Bytes p) {
    switch (op) {
      case 0x0f43: return StretchDib(p);
      case 0x0626:  // MFCOMMENT, used for producer metadata in Word previews.
        return p.size() >= 4 && U16(p, 0) == 15 && U16(p, 2) <= p.size() - 4;
      case 0x02fb: {  // A font occupies a handle even in a bitmap-only metafile.
        auto slot = std::ranges::find_if_not(objects_, &std::optional<Object>::has_value);
        if (p.size() < 18 || slot == objects_.end()) return false;
        Object font{};
        font.font_height = 1;
        *slot = std::move(font);
        return true;
      }
      case 0x0102: case 0x0107: return p.size() >= 2;
      case 0x0209: return p.size() >= 4;
      case 0x020b:  // META_SETWINDOWORG (parameters are y, x).
      case 0x020c:  // META_SETWINDOWEXT
        if (p.size() < 4) return false;
        if (op == 0x020b) { state_.wx = I16(p, 2); state_.wy = I16(p, 0); }
        else { state_.ww = I16(p, 2); state_.wh = I16(p, 0); }
        return true;
      case 0x02fa:  // META_CREATEPENINDIRECT
      case 0x02fc: {  // META_CREATEBRUSHINDIRECT
        bool pen = op == 0x02fa;
        if (p.size() < (pen ? 10u : 8u)) return false;
        auto free = std::ranges::find_if_not(objects_, &std::optional<Object>::has_value);
        return Create(free - objects_.begin(), pen, U16(p, 0),
                      U32(p, pen ? 6 : 2), pen ? I16(p, 2) : 0);
      }
      case 0x012d: {  // META_SELECTOBJECT
        if (p.size() < 2) return false;
        uint32_t id = U16(p, 0);
        return Select(id & 0x8000 ? (id & 0x7fff) | 0x80000000u : id);
      }
      case 0x01f0: return p.size() >= 2 && Delete(U16(p, 0));
      case 0x0106: return p.size() >= 2 && FillMode(U16(p, 0));
      case 0x0104: return p.size() >= 2 && U16(p, 0) == 13;  // R2_COPYPEN
      case 0x0324: return p.size() >= 2 && Polygon(p.subspan<2>(), U16(p, 0));
      default: return false;
    }
  }

  std::optional<SkPoint> DevicePoint(double x, double y) const {
    if (!state_.ww || !state_.wh) return {};
    x = (state_.vx - left_ + (x - state_.wx) * state_.vw / state_.ww) * width_ / frame_width_;
    y = (state_.vy - top_ + (y - state_.wy) * state_.vh / state_.wh) * height_ / frame_height_;
    if (std::abs(x) > 65536 || std::abs(y) > 65536) return {};
    return SkPoint::Make(x, y);
  }

  bool CreateFont(Bytes p) {
    if (p.size() < 96) return false;
    const auto id = U32(p, 0);
    const int height = I32(p, 4);
    if (id >= objects_.size() || objects_[id] || !height || std::abs(double(height)) > 32768 ||
        I32(p, 12) || I32(p, 16)) return false;
    std::u16string name;
    for (size_t i = 32; i < 96 && U16(p, i); i += 2) name += static_cast<char16_t>(U16(p, i));
    bool italic = p[24] || name.ends_with(u" Italic");
    if (name.ends_with(u" Italic")) name.resize(name.size() - 7);
    auto family = base::UTF16ToUTF8(name);
    SkFontStyle style(std::clamp(I32(p, 20), 1, 1000), SkFontStyle::kNormal_Width,
                      italic ? SkFontStyle::kItalic_Slant : SkFontStyle::kUpright_Slant);
    Object font{};
    font.face = skia::DefaultFontMgr()->matchFamilyStyle(family.c_str(), style);
    if (!font.face) font.face = skia::DefaultFontMgr()->matchFamilyStyle("serif", style);
    font.font_height = height;
    objects_[id] = std::move(font);
    return true;
  }

  bool TextOut(Bytes p) {
    // EmrText offsets are measured from the eight-byte record header.
    if (p.size() < 68 || !state_.font.font_height || !state_.font.face || U32(p, 44) ||
        state_.text_align != 24 || !state_.wh) return false;
    const size_t count = U32(p, 36), offset = U32(p, 40), dx = U32(p, 64);
    if (offset < 76 || offset - 8 > p.size() || count > (p.size() - (offset - 8)) / 2 ||
        count > points_left_ || (dx && (dx < 76 || dx - 8 > p.size() || count > (p.size() - (dx - 8)) / 4))) return false;
    const double pixels = std::abs(state_.font.font_height * state_.vh / state_.wh * height_ / frame_height_);
    if (!pixels || pixels > 4096) return false;
    SkFont font(state_.font.face, pixels);
    font.setEdging(SkFont::Edging::kAntiAlias);
    SkPaint paint;
    paint.setColor(state_.text_color);
    std::u16string text;
    for (size_t i = 0; i < count; ++i) text += static_cast<char16_t>(U16(p, offset - 8 + i * 2));
    SkAutoCanvasRestore restore(&canvas_, true);
    if (state_.clip) canvas_.clipPath(*state_.clip);
    double x = I32(p, 28);
    const int y = I32(p, 32);
    for (size_t i = 0; i < count;) {
      auto at = DevicePoint(x, y);
      if (!at) return false;
      size_t length = dx ? 1 : count;
      if (dx && text[i] >= 0xd800 && text[i] <= 0xdbff && i + 1 < count &&
          text[i + 1] >= 0xdc00 && text[i + 1] <= 0xdfff) ++length;
      const double work = std::min(double(width_), pixels * length) * std::min(double(height_), pixels);
      if (work > pixels_left_) return false;
      pixels_left_ -= work;
      canvas_.drawSimpleText(std::u16string_view(text).substr(i, length).data(), length * 2, SkTextEncoding::kUTF16, at->x(), at->y(), font, paint);
      if (dx) for (size_t j = 0; j < length; ++j) x += I32(p, dx - 8 + (i + j) * 4);
      i += length;
    }
    points_left_ -= count;
    painted_ |= count != 0;
    return true;
  }

  bool Emf(uint32_t op, Bytes p) {
    switch (op) {
      case 9: case 10: case 11: case 12: {  // Window/viewport extent/origin.
        if (p.size() < 8) return false;
        double x = I32(p, 0), y = I32(p, 4);
        if (op == 9) { state_.ww = x; state_.wh = y; }
        if (op == 10) { state_.wx = x; state_.wy = y; }
        if (op == 11) { state_.vw = x; state_.vh = y; }
        if (op == 12) { state_.vx = x; state_.vy = y; }
        return true;
      }
      case 17: return p.size() >= 4 && U32(p, 0) == 8;  // MM_ANISOTROPIC
      case 13: return p.size() >= 8;  // Brush origin has no effect on solid brushes.
      case 21: return p.size() >= 4;  // Stretch mode applies only to bitmaps.
      case 22:
        if (p.size() < 4) return false;
        state_.text_align = U32(p, 0);
        return true;
      case 24:
        if (p.size() < 4) return false;
        state_.text_color = Color(U32(p, 0));
        return true;
      case 18: case 25: case 48:
        return p.size() >= 4;
      case 19: return p.size() >= 4 && FillMode(U32(p, 0));
      case 20: return p.size() >= 4 && U32(p, 0) == 13;
      case 33:  // EMR_SAVEDC
        if (saved_.size() >= 32) return false;
        saved_.push_back(state_);
        return true;
      case 34:  // EMR_RESTOREDC
        if (p.size() < 4 || I32(p, 0) != -1 || saved_.empty()) return false;
        state_ = saved_.back();
        saved_.pop_back();
        return true;
      case 37: return p.size() >= 4 && Select(U32(p, 0));
      case 39: return p.size() >= 16 && Create(U32(p, 0), false, U32(p, 4), U32(p, 8), 0);
      case 40: return p.size() >= 4 && Delete(U32(p, 0));
      case 27: {
        if (p.size() < 8 || !building_path_) return false;
        auto point = DevicePoint(I32(p, 0), I32(p, 4));
        if (!point) return false;
        path_.moveTo(*point);
        return true;
      }
      case 59:
        path_.reset();
        path_.setFillType(state_.fill);
        building_path_ = true;
        return true;
      case 60:
        if (!building_path_) return false;
        building_path_ = false;
        complete_path_ = path_.detach();
        return true;
      case 61:
        if (!building_path_) return false;
        path_.close();
        return true;
      case 62: {
        if (!complete_path_) return false;
        SkPaint paint;
        paint.setColor(state_.brush.color);
        paint.setAntiAlias(true);
        if (state_.brush.visible) {
          auto bounds = complete_path_->getBounds();
          double cost = std::min<double>(width_, bounds.width() + 2) * std::min<double>(height_, bounds.height() + 2);
          if (cost > pixels_left_) return false;
          pixels_left_ -= cost;
          SkAutoCanvasRestore restore(&canvas_, true);
          if (state_.clip) canvas_.clipPath(*state_.clip);
          canvas_.drawPath(*complete_path_, paint);
          painted_ = true;
        }
        complete_path_.reset();
        return true;
      }
      case 67:
        if (!complete_path_ || p.size() < 4 || U32(p, 0) != 5) return false;
        state_.clip = std::exchange(complete_path_, std::nullopt);
        return true;
      case 70:  // Public GDI comments can carry alternative representations.
        return p.size() >= 12 && U32(p, 0) >= 8 && U32(p, 0) <= p.size() - 4 && U32(p, 4) == 0x43494447 &&
               (U32(p, 8) == 0x80000001 || U32(p, 8) == 0x40000004);
      case 75:
        if (p.size() < 8 || U32(p, 0) || U32(p, 4) != 5) return false;
        state_.clip.reset();
        return true;
      case 82: return CreateFont(p);
      case 84: return TextOut(p);
      case 89: {
        if (!building_path_ || p.size() < 20) return false;
        const auto count = U32(p, 16);
        if (count > points_left_ || count > (p.size() - 20) / 4) return false;
        points_left_ -= count;
        for (size_t i = 0; i < count; ++i) {
          auto point = DevicePoint(I16(p, 20 + 4 * i), I16(p, 22 + 4 * i));
          if (!point) return false;
          path_.lineTo(*point);
        }
        return true;
      }
      case 86: return p.size() >= 20 && Polygon(p.subspan<20>(), U32(p, 16));
      case 91: {  // EMR_POLYPOLYGON16
        if (p.size() < 24) return false;
        size_t n = U32(p, 16);
        if (!n || n > (p.size() - 24) / 4 || n > U32(p, 20)) return false;
        return Polygon(p.subspan(24 + 4 * n), U32(p, 20), p.subspan(24u, 4 * n));
      }
      case 95:  // EMR_EXTCREATEPEN with a solid brush or null pen.
        return p.size() >= 44 && U32(p, 28) == 0 &&
               Create(U32(p, 0), true, U32(p, 20), U32(p, 32), U32(p, 24));
      default: return false;
    }
  }

  SkPathBuilder path_;
  bool building_path_ = false;
  std::optional<SkPath> complete_path_;
  SkCanvas canvas_;
  const int width_, height_;
  double left_ = 0, top_ = 0, frame_width_ = 1, frame_height_ = 1;
  std::vector<std::optional<Object>> objects_;
  State state_;
  std::vector<State> saved_;
  size_t points_left_ = 250000;
  double pixels_left_ = 64 * 1024 * 1024;
  bool painted_ = false;
};

}  // namespace

SkBitmap DecodeMetafile(Bytes bytes, gfx::Size size) {
  const bool placeable = bytes.size() >= 40 && U32(bytes, 0) == 0x9ac6cdd7;
  const bool enhanced = bytes.size() >= 88 && U32(bytes, 0) == 1 && U32(bytes, 40) == 0x464d4520;
  if (!placeable && !enhanced) return {};
  SkBitmap bitmap;
  if (size.IsEmpty() || int64_t{size.width()} * size.height() > 4 * 1024 * 1024 ||
      bytes.size() > 16 * 1024 * 1024 || !bitmap.tryAllocN32Pixels(size.width(), size.height()))
    return {};
  bitmap.eraseColor(SK_ColorTRANSPARENT);
  if (!Player(bitmap).Play(bytes)) return {};
  bitmap.setImmutable();
  return bitmap;
}

}  // namespace croffice
