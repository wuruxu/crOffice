#include "crOffice/engine/model.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>
#include <numbers>
#include <set>
#include <tuple>

#include "base/i18n/unicodestring.h"
#include "base/strings/string_split.h"
#include "base/time/time.h"
#include "third_party/icu/source/common/unicode/locid.h"
#include "third_party/icu/source/i18n/unicode/smpdtfmt.h"
#include "third_party/skia/include/core/SkPathBuilder.h"
#include "third_party/skia/include/core/SkPathMeasure.h"

#include "base/numerics/checked_math.h"
#include "base/numerics/clamped_math.h"
#include "base/numerics/safe_conversions.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_util.h"
#include "base/strings/stringprintf.h"
#include "base/strings/utf_string_conversions.h"
#include "ui/gfx/color_utils.h"
#include "ui/gfx/geometry/rect_f.h"
#include "ui/gfx/geometry/vector3d_f.h"

namespace croffice::ooxml {
namespace {
Node* Placeholder(Node* shape) {
  auto* props = First(shape, P, shape && shape->Is(P, "pic") ? "nvPicPr" :
                     shape && shape->Is(P, "graphicFrame") ? "nvGraphicFramePr" : "nvSpPr");
  return First(First(props, P, "nvPr"), P, "ph");
}
bool Flag(Node* node, std::string_view name) {
  auto value = Attr(node, name);
  return value == "1" || value == "true";
}

void Orient(gfx::Transform& matrix, Node* transform) {
  int angle = 0;
  base::StringToInt(Attr(transform, "rot"), &angle);
  matrix.Rotate(angle / 60000.0);
  matrix.Scale(Flag(transform, "flipH") ? -1 : 1, Flag(transform, "flipV") ? -1 : 1);
}

// Work in slide pixels, retaining fractional EMUs until the view is placed.
struct Placement {
  gfx::SizeF size;
  gfx::Transform matrix;
  bool zero_width = false, zero_height = false;
  raw_ptr<Node> transform = nullptr;
};

std::optional<gfx::RectF> Coordinates(Node* transform, std::string_view offset,
                                      std::string_view extent, bool line = false) {
  auto* off = First(transform, A, offset);
  auto* ext = First(transform, A, extent);
  int64_t x, y, w, h;
  if (!base::StringToInt64(Attr(off, "x"), &x) || !base::StringToInt64(Attr(off, "y"), &y) ||
      !base::StringToInt64(Attr(ext, "cx"), &w) || !base::StringToInt64(Attr(ext, "cy"), &h) ||
      w < 0 || h < 0 || ((!w || !h) && !line)) return {};
  return gfx::RectF(x / 9525.0, y / 9525.0, w / 9525.0, h / 9525.0);
}

std::optional<Placement> Bounds(Node* shape) {
  auto* transform = shape->Is(P, "graphicFrame") ? First(shape, P, "xfrm") : First(First(shape, P, "spPr"), A, "xfrm");
  const auto preset = Attr(First(First(shape, P, "spPr"), A, "prstGeom"), "prst");
  const bool line = shape->Is(P, "cxnSp") || preset == "line" || preset == "straightConnector1" || preset == "bentConnector3";
  auto rect = Coordinates(transform, "off", "ext", line);
  if (!rect) return {};
  gfx::Transform matrix;
  matrix.Translate(rect->CenterPoint().x(), rect->CenterPoint().y());
  Orient(matrix, transform);
  matrix.Translate(-rect->width() / 2, -rect->height() / 2);
  return Placement{gfx::SizeF(rect->width() > 0 ? rect->width() : 1.f, rect->height() > 0 ? rect->height() : 1.f), matrix, rect->width() == 0, rect->height() == 0, transform};
}

gfx::Transform GroupTransform(Node* xfrm, gfx::Transform parent) {
  auto outer = Coordinates(xfrm, "off", "ext");
  auto inner = Coordinates(xfrm, "chOff", "chExt");
  if (outer && inner) {
    parent.Translate(outer->CenterPoint().x(), outer->CenterPoint().y());
    Orient(parent, xfrm);
    parent.Scale(outer->width() / inner->width(), outer->height() / inner->height());
    parent.Translate(-inner->CenterPoint().x(), -inner->CenterPoint().y());
  }
  return parent;
}

bool SetSlideCoordinate(Node* node, const char* name, double pixels, int64_t origin = 0) {
  const double emus = std::round(pixels * 9525.);
  if (!base::IsValueInRangeForNumericType<int64_t>(emus)) return false;
  int64_t position;
  if (!base::CheckAdd(origin, static_cast<int64_t>(emus)).AssignIfValid(&position)) return false;
  node->SetAttr(name, base::NumberToString(position));
  return true;
}

bool GroupAllowsMovement(Node* node) {
  for (; node; node = node->parent) {
    if (!node->Is(P, "grpSp")) continue;
    auto* nv = First(First(node, P, "nvGrpSpPr"), P, "cNvGrpSpPr");
    auto* locks = First(nv, A, "grpSpLocks");
    if (Flag(locks, "noSelect") || Flag(locks, "noMove")) return false;
  }
  return true;
}

std::string Key(Node* ph, bool by_type) {
  auto key = ph->Attr(by_type ? "type" : "idx");
  return key.empty() ? (by_type ? "obj" : "0") : key;
}
std::string MasterPlaceholderType(std::string type) {
  if (type == "ctrTitle") return "title";
  if (type == "subTitle" || type == "obj" || type == "chart" || type == "tbl" ||
      type == "clipArt" || type == "dgm" || type == "media" || type == "pic") return "body";
  return type;
}
using Rects = std::map<std::string, Placement>;
void Placeholders(Node* root, bool master, const Rects& inherited, Rects& result,
                  std::map<std::string, Node*>& sources) {
  Node* tree = First(First(root, P, "cSld"), P, "spTree");
  if (!tree) return;
  for (auto* shape : tree->All(P, "sp")) {
    auto* ph = Placeholder(shape);
    if (!ph) continue;
    sources.emplace(Key(ph, master), shape);
    auto rect = Bounds(shape);
    if (!rect && !master) {
      auto kind = MasterPlaceholderType(Key(ph, true));
      if (auto it = inherited.find(kind); it != inherited.end()) rect = it->second;
    }
    if (rect) result.emplace(Key(ph, master), *rect);
  }
}

struct TableStyles {
  std::string default_id;
  std::map<std::string, Node*> definitions;
};

struct SlideLayout {
  raw_ptr<const TableStyles> table_styles = nullptr;
  raw_ptr<Node> master_tree = nullptr;
  std::string master_path;
  raw_ptr<const Relationships> default_links = nullptr;
  Relationships master_links, layout_links, theme_links;
  bool background_from_master = false, date_placeholder_enabled = true;
  Rects bounds;
  std::map<std::string, Node*> placeholders;
  std::map<std::string, Node*> master_placeholders;
  raw_ptr<Node> master_styles = nullptr;
  raw_ptr<Node> defaults = nullptr;
  raw_ptr<Node> fonts = nullptr;
  raw_ptr<Node> color_scheme = nullptr;
  raw_ptr<Node> object_defaults = nullptr;
  raw_ptr<Node> format_scheme = nullptr;
  std::vector<Node*> line_styles, effect_styles;
  raw_ptr<Node> background = nullptr;
  raw_ptr<Node> master_map = nullptr;
  raw_ptr<Node> layout_override = nullptr;
};

std::optional<Placement> ShapePlacement(Node* shape, const SlideLayout& layout) {
  if (auto rect = Bounds(shape)) return rect;
  if (auto* ph = Placeholder(shape)) {
    if (auto it = layout.bounds.find(Key(ph, false)); it != layout.bounds.end()) return it->second;
  }
  return {};
}

struct SlideColors {
  raw_ptr<Node> scheme = nullptr;
  raw_ptr<Node> mapping = nullptr;
  std::optional<uint32_t> ThemeColor(std::string key) const {
    auto mapped = Attr(mapping, key);
    if (!mapped.empty()) key = mapped;
    else if (key == "tx1") key = "dk1";
    else if (key == "tx2") key = "dk2";
    else if (key == "bg1") key = "lt1";
    else if (key == "bg2") key = "lt2";
    auto* entry = First(scheme, A, key);
    // A theme slot defines a color, never a reference back into the same scheme.
    if (!entry || First(entry, A, "schemeClr")) return {};
    return Resolve(entry, true);
  }
  uint32_t DefaultColor(const char* key, uint32_t fallback) const {
    return ThemeColor(key).value_or(fallback) & 0xffffff;
  }
  std::optional<uint32_t> Resolve(Node* fill, bool with_alpha = false, std::optional<uint32_t> placeholder = {}) const {
    auto color_node = [fill](const char* name) {
      return fill && fill->Is(A, name) ? fill : First(fill, A, name);
    };
    Node* source = color_node("schemeClr");
    uint32_t color;
    if (source) {
      const auto key = source->Attr("val");
      auto value = key == "phClr" ? placeholder : ThemeColor(key);
      if (!value) return {};
      color = *value;
    } else if ((source = color_node("hslClr"))) {
      int hue;
      if (!base::StringToInt(source->Attr("hue"), &hue)) return {};
      color_utils::HSL hsl{std::clamp(hue / 21600000., 0., 1.),
          DrawingPercent(source->Attr("sat"), 0, 0, 1), DrawingPercent(source->Attr("lum"), 0, 0, 1)};
      color = color_utils::HSLToSkColor(hsl, 255);
    } else if ((source = color_node("scrgbClr"))) {
      auto channel = [&](const char* key) {
        double linear = DrawingPercent(source->Attr(key), 0, 0, 1);
        return static_cast<float>(linear <= .0031308 ? 12.92 * linear : 1.055 * std::pow(linear, 1. / 2.4) - .055);
      };
      color = SkColor4f{channel("r"), channel("g"), channel("b"), 1}.toSkColor();
    } else if ((source = color_node("prstClr"))) {
      auto named = PresetColor(source->Attr("val"));
      if (!named) return {};
      color = *named;
    } else {
      source = color_node("srgbClr");
      std::string value;
      if (source) value = source->Attr("val");
      else {
        source = color_node("sysClr");
        value = Attr(source, "lastClr");
      }
      if (value.size() != 6 || !base::HexStringToUInt(value, &color)) return {};
      color |= SK_ColorBLACK;
    }
    color = ApplyDrawingColorTransforms(source, color);
    return with_alpha ? color : color & 0xffffff;
  }
};

Node* ThemeFill(Node* reference, const SlideLayout& style) {
  size_t index;
  if (!base::StringToSizeT(Attr(reference, "idx"), &index)) return nullptr;
  auto* list = First(style.format_scheme, A, index >= 1000 ? "bgFillStyleLst" : "fillStyleLst");
  if (index >= 1000) index -= 1000;
  if (!list || !index) return nullptr;
  for (const auto& fill : list->children)
    if (Namespace(fill->uri) == A && --index == 0) return fill.get();
  return nullptr;
}

SlideGradient ReadGradient(Node* gradient, const SlideColors& colors, std::optional<uint32_t> placeholder,
                          Node* inherited = nullptr) {
  SlideGradient result;
  if (!gradient) return result;
  auto* stops = First(gradient, A, "gsLst");
  if (!stops) stops = First(inherited, A, "gsLst");
  if (!stops) return result;
  auto* path = First(gradient, A, "path");
  auto* linear = First(gradient, A, "lin");
  if (!path && !linear) {
    path = First(inherited, A, "path");
    linear = First(inherited, A, "lin");
  }
  if (path) {
    using Path = SlideGradient::Path;
    const auto type = Attr(path, "path");
    result.path = type == "circle" ? Path::kCircle : type == "rect" ? Path::kRectangle : Path::kShape;
    auto* rect = First(path, A, "fillToRect");
    auto edge = [&](const char* key) { return DrawingPercent(Attr(rect, key), .5, -100, 100); };
    const double left = edge("l"), top = edge("t");
    result.focus = gfx::RectF(left, top, std::max(0., 1 - left - edge("r")), std::max(0., 1 - top - edge("b")));
  }
  for (auto* stop : stops->All(A, "gs")) {
    if (auto color = colors.Resolve(stop, true, placeholder))
      result.stops.emplace_back(DrawingPercent(stop->Attr("pos"), 0, 0, 1), *color);
  }
  std::stable_sort(result.stops.begin(), result.stops.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  if (result.stops.empty()) return result;
  if (result.stops.front().first > 0) result.stops.insert(result.stops.begin(), {0, result.stops.front().second});
  if (result.stops.back().first < 1) result.stops.emplace_back(1, result.stops.back().second);
  int angle = 0;
  base::StringToInt(Attr(linear, "ang"), &angle);
  result.angle = angle / 60000.;
  result.scaled = Flag(linear, "scaled");
  auto rotation = Attr(gradient, "rotWithShape");
  if (rotation.empty()) rotation = Attr(inherited, "rotWithShape");
  result.rotate_with_shape = rotation != "0" && rotation != "false";
  return result;
}

void ReadPictureEffects(InlinePicture& picture, Node* blip, const SlideColors& colors,
                        std::optional<uint32_t> placeholder = {}) {
  if (!blip) return;
  for (const auto& effect : blip->children) {
    if (effect->Is(A, "alphaModFix"))
      picture.opacity *= DrawingPercent(effect->Attr("amt"), 1, 0, 1);
    if (effect->Is(A, "duotone")) {
      std::array<uint32_t, 2> endpoints;
      size_t count = 0;
      for (const auto& node : effect->children) {
        if (Namespace(node->uri) != A) continue;
        auto color = colors.Resolve(node.get(), false, placeholder);
        if (!color || count == endpoints.size()) { count = 0; break; }
        endpoints[count++] = *color;
      }
      if (count == endpoints.size()) picture.duotone = endpoints;
    }
  }
}

SlidePictureFill ReadSlidePictureFill(Node* picture, const Package& package, const Relationships& links,
                                     const SlideColors& colors, std::optional<uint32_t> placeholder, gfx::Size size) {
  SlidePictureFill result;
  if (!picture) return result;
  auto* blip = First(picture, A, "blip");
  auto part = EmbeddedImage(package, links, blip, false);
  auto svg = EmbeddedSvg(package, links, blip);
  auto source = PictureSource(picture);
  if ((part.empty() && svg.empty()) || source.IsEmpty()) return result;
  if (auto* tile = First(picture, A, "tile")) {
    unsigned dpi = 0;
    base::StringToUint(Attr(picture, "dpi"), &dpi);
    const float pixel = dpi ? 96.f / dpi : 1.f;
    auto scale = [&](const char* name) { return static_cast<float>(pixel * DrawingPercent(Attr(tile, name), 1, 0, 1000)); };
    auto offset = [&](const char* name) {
      int64_t emu = 0;
      base::StringToInt64(Attr(tile, name), &emu);
      return static_cast<float>(emu / 9525.);
    };
    const auto align = Attr(tile, "algn"), flip = Attr(tile, "flip");
    const float x = align == "ctr" || align == "t" || align == "b" ? .5f :
                    align == "r" || align == "tr" || align == "br" ? 1.f : 0.f;
    const float y = align == "ctr" || align == "l" || align == "r" ? .5f :
                    align == "b" || align == "bl" || align == "br" ? 1.f : 0.f;
    result.tile = SlidePictureFill::Tile{scale("sx"), scale("sy"), x, y, offset("tx"), offset("ty"),
                                        flip == "x" || flip == "xy", flip == "y" || flip == "xy"};
    result.picture = InlinePicture{std::move(part), size, {}, 0, source};
    result.picture->svg_part = std::move(svg);
    ReadPictureEffects(*result.picture, blip, colors, placeholder);
    return result;
  }
  auto* fill_rect = First(First(picture, A, "stretch"), A, "fillRect");
  auto inset = [&](const char* side, int extent) {
    return base::ClampRound(extent * DrawingPercent(Attr(fill_rect, side), 0, -100, 100));
  };
  gfx::Rect dest(size);
  dest.Inset(gfx::Insets::TLBR(inset("t", size.height()), inset("l", size.width()),
                               inset("b", size.height()), inset("r", size.width())));
  auto visible = gfx::IntersectRects(dest, gfx::Rect(size));
  if (visible.IsEmpty()) return result;
  const float sx = source.width() / dest.width(), sy = source.height() / dest.height();
  source = gfx::RectF(source.x() + (visible.x() - dest.x()) * sx, source.y() + (visible.y() - dest.y()) * sy,
                      visible.width() * sx, visible.height() * sy);
  result.picture = InlinePicture{std::move(part), visible.size(), {}, 0, source};
  result.picture->svg_part = std::move(svg);
  ReadPictureEffects(*result.picture, blip, colors, placeholder);
  result.picture_origin = visible.origin();
  return result;
}

SlideBackground ReadBackground(Node* bg, const SlideLayout& style, const SlideColors& colors,
                               const Package& package, const Relationships& owner_links, gfx::Size size) {
  auto* owner = First(bg, P, "bgPr");
  Node* solid = First(owner, A, "solidFill");
  Node* gradient = First(owner, A, "gradFill");
  Node* picture = First(owner, A, "blipFill");
  const Relationships* links = &owner_links;
  auto* reference = First(bg, P, "bgRef");
  auto placeholder = colors.Resolve(reference, true);
  if (auto* fill = ThemeFill(reference, style)) {
    solid = fill->Is(A, "solidFill") ? fill : nullptr;
    gradient = fill->Is(A, "gradFill") ? fill : nullptr;
    picture = fill->Is(A, "blipFill") ? fill : nullptr;
    links = &style.theme_links;
  }
  uint32_t base_color = SK_ColorBLACK | colors.DefaultColor("bg1", 0xffffff);
  if (!solid && !gradient && placeholder) base_color = *placeholder;
  SlideBackground result{colors.Resolve(solid, true, placeholder).value_or(base_color), ReadGradient(gradient, colors, placeholder)};
  result.image = ReadSlidePictureFill(picture, package, *links, colors, placeholder, size);
  return result;
}

std::optional<std::u16string> SlideDate(Node* field, const std::string& language, base::Time time) {
  if (!field || !field->Is(A, "fld")) return {};
  auto type = base::ToLowerASCII(field->Attr("type"));
  if (!type.starts_with("datetime")) return {};
  int format = 1;
  if (type != "datetime" && type != "datetimefigureout" &&
      (!base::StringToInt(std::string_view(type).substr(8), &format) || format < 1 || format > 13)) return {};
  UErrorCode status = U_ZERO_ERROR;
  auto locale = language.empty() ? icu::Locale::getDefault() : icu::Locale::forLanguageTag(language, status);
  if (U_FAILURE(status)) return {};
  // Office defines distinct day-first and month-first US formats. For other
  // locales ICU supplies native ordering, separators, calendar and day periods.
  constexpr std::array us{u"M/d/yyyy", u"EEEE, MMMM d, yyyy", u"d MMMM yyyy", u"MMMM d, yyyy",
      u"dd-MMM-yy", u"MMMM yy", u"MMM-yy", u"M/d/yyyy h:mm a", u"M/d/yyyy h:mm:ss a",
      u"HH:mm", u"HH:mm:ss", u"h:mm a", u"h:mm:ss a"};
  constexpr std::array skeletons{u"yMd", u"yMMMMEEEEd", u"yMMMMd", u"yMMMMd", u"yyMMMd",
      u"yyMMMM", u"yyMMM", u"yMdhm", u"yMdhms", u"Hm", u"Hms", u"hm", u"hms"};
  std::unique_ptr<icu::DateFormat> formatter;
  if (std::string_view(locale.getLanguage()) == "en" &&
      (!*locale.getCountry() || std::string_view(locale.getCountry()) == "US"))
    formatter = std::make_unique<icu::SimpleDateFormat>(icu::UnicodeString(us[format - 1]), locale, status);
  else
    formatter.reset(icu::DateFormat::createInstanceForSkeleton(icu::UnicodeString(skeletons[format - 1]), locale, status));
  if (U_FAILURE(status) || !formatter) return {};
  icu::UnicodeString result;
  formatter->format(time.InMillisecondsFSinceUnixEpochIgnoringNull(), result);
  return base::i18n::UnicodeStringToString16(result);
}

struct TextLanguage { std::string primary, alternate; };

void ThemeFontReference(Node* reference, Run& run) {
  const auto index = Attr(reference, "idx");
  if (index != "major" && index != "minor") return;
  const std::string prefix = index == "major" ? "+mj-" : "+mn-";
  run.family = prefix + "lt";
  run.east_asian_family = prefix + "ea";
  run.complex_family = prefix + "cs";
}

void ResolveThemeFonts(Node* scheme, const TextLanguage& language, Run& run) {
  for (auto* family : {&run.family, &run.east_asian_family, &run.complex_family}) {
    if (!family->starts_with("+mj-") && !family->starts_with("+mn-")) continue;
    auto* group = First(scheme, A, family->starts_with("+mj-") ? "majorFont" : "minorFont");
    *family = ThemeTypeface(group, family->ends_with("-lt") ? "latin" : family->ends_with("-ea") ? "ea" : "cs",
                            language.primary, language.alternate);
  }
  run.high_ansi_family = run.family;
}

std::optional<DrawingShadow> ReadShadow(Node* effects, std::string_view type, const SlideColors& colors,
                                         std::optional<uint32_t> placeholder = {}) {
  auto* node = First(effects, A, type);
  auto color = colors.Resolve(node, true, placeholder);
  return ReadDrawingShadow(node, color);
}

void TextProperties(Node* props, const SlideColors& colors, Run& run, TextLanguage& language) {
  if (!props) return;
  if (auto* effects = props->First(A, "effectLst")) {
    run.shadow = ReadShadow(effects, "outerShdw", colors);
    run.inner_shadow = ReadShadow(effects, "innerShdw", colors);
  }
  if (auto lang = props->Attr("lang"); !lang.empty()) language.primary = std::move(lang);
  if (auto lang = props->Attr("altLang"); !lang.empty()) language.alternate = std::move(lang);
  if (auto color = colors.Resolve(First(props, A, "solidFill"))) run.rgb = color;
  if (!Attr(props, "b").empty()) run.complex_bold = run.bold = Flag(props, "b");
  if (!Attr(props, "i").empty()) run.complex_italic = run.italic = Flag(props, "i");
  if (auto* highlight = First(props, A, "highlight")) {
    auto color = colors.Resolve(highlight, true);
    run.highlight = color && SkColorGetA(*color) ? std::optional(*color & 0xffffffu) : std::nullopt;
  }
  const auto caps = Attr(props, "cap");
  if (caps == "all" || caps == "small" || caps == "none") {
    run.all_caps = caps == "all";
    run.small_caps = caps == "small";
  }
  int threshold;
  if (base::StringToInt(Attr(props, "kern"), &threshold) && threshold >= 0 && threshold <= 400000)
    run.kerning_threshold = threshold;
  if (props->First(A, "uFillTx")) run.underline_color.reset();
  if (auto* fill = props->First(A, "uFill")) {
    if (fill->First(A, "noFill")) run.underline_color = 0;
    else if (auto color = colors.Resolve(fill->First(A, "solidFill"), true)) run.underline_color = color;
  }
  const auto underline = Attr(props, "u");
  if (!underline.empty()) {
    using Line = Run::Underline;
    using Pattern = Run::LinePattern;
    struct UnderlineStyle { std::string_view name; Line line; Pattern pattern; bool heavy = false; };
    static constexpr UnderlineStyle styles[] = {
        {"none", Line::kNone, Pattern::kSolid}, {"words", Line::kWords, Pattern::kSolid},
        {"sng", Line::kSingle, Pattern::kSolid}, {"dbl", Line::kDouble, Pattern::kSolid},
        {"heavy", Line::kSingle, Pattern::kHeavy, true},
        {"dotted", Line::kSingle, Pattern::kDotted}, {"dottedHeavy", Line::kSingle, Pattern::kDotted, true},
        {"dash", Line::kSingle, Pattern::kDashed}, {"dashHeavy", Line::kSingle, Pattern::kDashed, true},
        {"dashLong", Line::kSingle, Pattern::kLongDash}, {"dashLongHeavy", Line::kSingle, Pattern::kLongDash, true},
        {"dotDash", Line::kSingle, Pattern::kDotDash}, {"dotDashHeavy", Line::kSingle, Pattern::kDotDash, true},
        {"dotDotDash", Line::kSingle, Pattern::kDotDotDash}, {"dotDotDashHeavy", Line::kSingle, Pattern::kDotDotDash, true},
        {"wavy", Line::kSingle, Pattern::kWavy}, {"wavyHeavy", Line::kSingle, Pattern::kWavy, true},
        {"wavyDbl", Line::kSingle, Pattern::kDoubleWave}};
    auto style = std::ranges::find(styles, underline, &UnderlineStyle::name);
    if (style != std::end(styles)) {
      run.underline = style->line;
      run.slide_underline = style->pattern;
      run.heavy_underline = style->heavy;
    }
  }
  const auto strike = Attr(props, "strike");
  if (strike == "sngStrike" || strike == "dblStrike" || strike == "noStrike") {
    run.strike = strike == "sngStrike";
    run.double_strike = strike == "dblStrike";
  }
  int spacing;
  if (base::StringToInt(Attr(props, "spc"), &spacing))
    run.tracking = std::clamp(spacing, -400000, 400000) / 75.f;
  run.baseline_rise = DrawingPercent(Attr(props, "baseline"), run.baseline_rise, -21475, 21475);
  int hundredths;
  if (base::StringToInt(Attr(props, "sz"), &hundredths) && hundredths >= 100 && hundredths <= 400000) {
    run.slide_font_hundredths = hundredths;
    run.size = std::clamp(base::ClampRound(hundredths / 75.), 1, 512);
  }
  auto font = [&](const char* tag, std::string& family) {
    auto name = Attr(First(props, A, tag), "typeface");
    if (name.empty()) return;
    family = std::move(name);
  };
  font("latin", run.family);
  font("ea", run.east_asian_family);
  font("cs", run.complex_family);
}

struct SlideContent {
  std::string kinsoku_language;
  std::shared_ptr<const std::pair<std::u16string, std::u16string>> kinsoku;
  int64_t slide_number = 1;
  base::Time field_time = base::Time::Now();
  bool fixed_objects = false;
  base::span<Node* const> cell_style_parts;
  Relationships links;
  SlideColors colors;
  std::map<Node*, int> shapes;
  std::map<Node*, std::pair<gfx::PointF, double>> rotation_origins;
  struct Connector { int shape; std::string start, end; unsigned start_site, end_site; gfx::PointF first, last; gfx::Transform parent; };
  struct SiteGeometry { raw_ptr<Node> shape; gfx::Size size; Placement placement; gfx::Transform parent; };
  std::map<int, SiteGeometry> site_geometry;
  std::vector<Connector> connectors;
  raw_ptr<Node> text_body = nullptr;
  size_t body_id = 0;
};

void ReadPositionAnimation(Node* animation, OfficeDocument::SlideEffect& effect) {
  auto* behavior = animation->First(P, "cBhvr");
  const auto axis = Value(First(First(behavior, P, "attrNameLst"), P, "attrName"));
  if (axis != "ppt_x" && axis != "ppt_y") return;
  const auto mode = animation->Attr("calcmode");
  if (!mode.empty() && mode != "lin") return;
  auto* list = animation->First(P, "tavLst");
  int duration;
  if (!base::StringToInt(Attr(First(behavior, P, "cTn"), "dur"), &duration) || duration <= 0) return;
  auto track = std::make_shared<OfficeDocument::SlideEffect::Track>();
  const std::string position = "#" + axis;
  const std::string half = axis == "ppt_x" ? "#ppt_w/2" : "#ppt_h/2";
  using Position = OfficeDocument::SlideEffect::Position;
  auto parse = [&](std::string_view value, int ms) -> std::optional<Position> {
    Position point{ms};
    if (value == position) point.relative = true;
    else if (value == "0-" + half) point.extent = -.5;
    else if (value == "1+" + half) { point.slide = 1; point.extent = .5; }
    else {
      std::string_view number(value);
      if (number.starts_with(position)) {
        number.remove_prefix(position.size());
        if (!number.starts_with('+') && !number.starts_with('-')) return {};
        point.relative = true;
        if (number.starts_with('+')) number.remove_prefix(1);
      }
      if (!base::StringToDouble(number, &point.slide) || !std::isfinite(point.slide)) return {};
    }
    return point;
  };
  if (list) {
    for (auto* key : list->All(P, "tav")) {
      int time;
      if (!key->Attr("fmla").empty() || !base::StringToInt(key->Attr("tm"), &time) ||
          time < 0 || time > 100000) return;
      const int ms = base::ClampRound(duration * (time / 100000.0));
      if (!track->empty() && ms <= track->back().ms) return;
      auto* val = key->First(P, "val");
      auto value = Attr(First(val, P, "strVal"), "val");
      if (value.empty()) value = Attr(First(val, P, "fltVal"), "val");
      auto point = parse(value, ms);
      if (!point) return;
      track->push_back(*point);
    }
  } else {
    const auto type = animation->Attr("valueType");
    if (!type.empty() && type != "num") return;
    auto from = animation->Attr("from"), to = animation->Attr("to"), by = animation->Attr("by");
    if (to.empty() && by.empty()) return;
    auto start = parse(from.empty() ? "0" : from, 0);
    auto finish = parse(to.empty() ? by : to, duration);
    if (!start || !finish) return;
    if (to.empty()) {
      finish->slide += start->slide;
      finish->extent += start->extent;
      finish->relative += start->relative;
    }
    track->push_back(*start);
    track->push_back(*finish);
  }
  if (track->size() < 2 || track->front().ms != 0 || track->back().ms != duration) return;
  (axis == "ppt_x" ? effect.x : effect.y) = std::move(track);
  effect.travel_ms = duration;
}

void ReadMotionPath(Node* animation, gfx::Size page, OfficeDocument::SlideEffect& effect) {
  auto* timing = First(animation->First(P, "cBhvr"), P, "cTn");
  int duration;
  if (!base::StringToInt(Attr(timing, "dur"), &duration) || duration <= 0 || page.IsEmpty()) return;
  const auto path = animation->Attr("path");
  std::string_view input(path);
  const auto trim = [&] { input = base::TrimWhitespaceASCII(input, base::TRIM_LEADING); };
  auto coordinate = [&](float& value, int extent) {
    trim();
    size_t n = input.starts_with('+') || input.starts_with('-') ? 1 : 0;
    const size_t first = n;
    while (n < input.size() && base::IsAsciiDigit(input[n])) ++n;
    const bool leading_dot = n == first && n < input.size() && input[n] == '.';
    if (n < input.size() && input[n] == '.') {
      ++n;
      while (n < input.size() && base::IsAsciiDigit(input[n])) ++n;
      if (leading_dot && n == first + 1) return false;
    } else if (n == first) return false;
    if (n < input.size() && base::ToUpperASCII(input[n]) == 'E') {
      size_t exponent = n + 1;
      if (exponent < input.size() && (input[exponent] == '+' || input[exponent] == '-')) ++exponent;
      if (exponent < input.size() && base::IsAsciiDigit(input[exponent])) {
        n = exponent + 1;
        while (n < input.size() && base::IsAsciiDigit(input[n])) ++n;
      }
    }
    auto token = input.substr(0, n);
    double number;
    // Office ignores a decimal point without a leading digit in motion paths.
    if (leading_dot) token.remove_prefix(first + 1);
    if (!base::StringToDouble(token, &number) || !std::isfinite(number) || std::abs(number) > 1000000) return false;
    if (leading_dot && input.front() == '-') number = -number;
    value = static_cast<float>(number * extent);
    input.remove_prefix(n);
    trim();
    if (input.starts_with(',')) input.remove_prefix(1);
    return true;
  };
  struct Sample { SkPoint point; double distance; };
  std::vector<Sample> samples;
  SkPoint current{}, start{};
  double distance = 0;
  trim();
  while (!input.empty()) {
    const char action = input.front();
    input.remove_prefix(1);
    const char op = base::ToUpperASCII(action);
    if (op == 'E') break;
    if (samples.size() >= 4096 || (samples.empty() && op != 'M')) return;
    auto point = [&](SkPoint& result) {
      if (!coordinate(result.fX, page.width()) || !coordinate(result.fY, page.height())) return false;
      if (op != action) result += current;
      return true;
    };
    SkPoint next;
    if (op == 'M') {
      if (!point(next)) return;
      start = next;
    } else if (op == 'L' || op == 'Z') {
      next = start;
      if (op == 'L' && !point(next)) return;
      distance += SkPoint::Distance(current, next);
    } else if (op == 'C') {
      SkPoint a, b;
      if (!point(a) || !point(b) || !point(next)) return;
      SkPathBuilder segment;
      segment.moveTo(current).cubicTo(a, b, next);
      SkPathMeasure curve(segment.detach(), false);
      const float length = curve.getLength();
      if (!std::isfinite(length)) return;
      const int steps = std::clamp(base::ClampCeil(length / 8), 1, 128);
      for (int i = 1; i < steps; ++i) {
        SkPoint sample;
        const float along = length * (float(i) / steps);
        if (!curve.getPosTan(along, &sample, nullptr)) return;
        samples.push_back({sample, distance + along});
      }
      distance += length;
    } else return;
    samples.push_back({next, distance});
    current = next;
    trim();
  }
  if (samples.empty() || !std::isfinite(distance)) return;
  const bool relative = animation->Attr("origin") == "layout";
  auto x = std::make_shared<OfficeDocument::SlideEffect::Track>();
  auto y = std::make_shared<OfficeDocument::SlideEffect::Track>();
  for (const auto& sample : samples) {
    const int ms = distance ? base::ClampRound(duration * (sample.distance / distance)) : 0;
    x->push_back({ms, sample.point.x() / page.width(), 0, relative});
    y->push_back({ms, sample.point.y() / page.height(), 0, relative});
  }
  effect.x = std::move(x);
  effect.y = std::move(y);
  effect.travel_ms = duration;
}

using SlideClock = OfficeDocument::SlideEffect::Clock;

SlideClock ReadClock(Node* node, int simple) {
  SlideClock clock;
  clock.simple = simple;
  const auto fill = node->Attr("fill");
  if (fill == "remove" || fill == "transition") clock.fill = SlideClock::kRemove;
  else if (fill == "hold") clock.fill = SlideClock::kHold;
  else if (fill == "freeze") clock.fill = SlideClock::kFreeze;
  clock.reverse = Flag(node, "autoRev");
  clock.accel = DrawingPercent(node->Attr("accel"), 0, 0, 1);
  clock.decel = DrawingPercent(node->Attr("decel"), 0, 0, 1);
  if (clock.accel + clock.decel > 1) clock.accel = clock.decel = 0;
  const auto repeat = node->Attr("repeatCount");
  const auto cap = node->Attr("repeatDur");
  const int cycle = base::ClampMul(simple, clock.reverse ? 2 : 1);
  int count, duration;
  if (repeat == "indefinite" || (repeat.empty() && !cap.empty())) clock.active = INT_MAX;
  else if (base::StringToInt(repeat, &count) && count >= 0)
    clock.active = base::ClampRound(double(cycle) * count / 1000);
  else clock.active = cycle;
  if (base::StringToInt(cap, &duration) && duration >= 0) clock.active = std::min(clock.active, duration);
  if (!simple) clock.active = 0;
  return clock;
}

std::optional<OfficeDocument::SlideEffect::ColorAnimation> ReadColorAnimation(Node* animation, const SlideColors& colors) {
  auto* behavior = animation->First(P, "cBhvr");
  auto* property = First(First(behavior, P, "attrNameLst"), P, "attrName");
  int duration;
  using Target = OfficeDocument::SlideEffect::ColorAnimation::Target;
  Target target;
  const auto name = Value(property);
  if (name == "fillcolor") target = Target::kFill;
  else if (name == "stroke.color") target = Target::kStroke;
  else if (name == "style.color") target = Target::kText;
  else return {};
  if (!base::StringToInt(Attr(First(behavior, P, "cTn"), "dur"), &duration) ||
      duration <= 0) return {};
  auto* start = animation->First(P, "from");
  auto from = start ? colors.Resolve(start, true) : std::optional<uint32_t>(SK_ColorBLACK);
  if (!from) return {};
  auto* end = animation->First(P, "to");
  auto to = colors.Resolve(end, true);
  if (!end) {
    auto* by = animation->First(P, "by");
    if (auto* rgb = First(by, P, "rgb")) {
      auto channel = [&](const char* key, int initial) {
        return std::clamp(initial + base::ClampRound(255 * DrawingPercent(rgb->Attr(key), 0, -1, 1)), 0, 255);
      };
      to = SkColorSetARGB(SkColorGetA(*from), channel("r", SkColorGetR(*from)),
                          channel("g", SkColorGetG(*from)), channel("b", SkColorGetB(*from)));
    } else if (auto* delta = First(by, P, "hsl")) {
      int angle;
      if (!base::StringToInt(delta->Attr("h"), &angle)) return {};
      color_utils::HSL hsl;
      color_utils::SkColorToHSL(*from, &hsl);
      hsl.h += angle / 21600000.;
      hsl.h -= std::floor(hsl.h);
      hsl.s = std::clamp(hsl.s + DrawingPercent(delta->Attr("s"), 0, -1, 1), 0., 1.);
      hsl.l = std::clamp(hsl.l + DrawingPercent(delta->Attr("l"), 0, -1, 1), 0., 1.);
      to = color_utils::HSLToSkColor(hsl, SkColorGetA(*from));
    }
  }
  if (!to) return {};
  return OfficeDocument::SlideEffect::ColorAnimation{target, *from, *to, duration, animation->Attr("clrSpc") == "hsl",
                                               animation->Attr("dir") == "ccw"};
}

void ReadSlideBuild(Node* timing, const SlideContent& content, gfx::Size page, OfficeDocument::SlideBuild& build,
                    base::span<const Block> blocks, size_t block_start) {
  if (!timing) return;
  struct TextSpan { int paragraph; size_t first, end; };
  std::map<int, std::vector<TextSpan>> text_spans;
  auto index_text = [&] {
    for (size_t i = 0; i < blocks.size(); ++i) {
      const auto& block = blocks[i];
      if (block.shape < 0 || block.slide_body > block_start + i) continue;
      auto& spans = text_spans[block.shape];
      size_t first = spans.empty() ? 0 : spans.back().end + 1;  // Paragraph break.
      size_t length = 0;
      for (const auto& run : block.runs) length += run.text.size();
      spans.push_back({static_cast<int>(block_start + i - block.slide_body), first, first + length});
    }
  };
  std::map<std::string, std::set<int>> targets;
  std::map<std::string, Node*> target_nodes;
  for (auto [owner, shape] : content.shapes) {
    for (auto* node = owner; node; node = node->parent) {
      if (!(node->Is(P, "sp") || node->Is(P, "pic") || node->Is(P, "grpSp") ||
            node->Is(P, "cxnSp") || node->Is(P, "graphicFrame"))) continue;
      for (const auto& child : node->children) {
        if (!child->Local().starts_with("nv")) continue;
        auto id = Attr(First(child.get(), P, "cNvPr"), "id");
        if (!id.empty()) { targets[id].insert(shape); target_nodes.try_emplace(id, node); }
        break;
      }
    }
  }
  struct ParagraphBuild {
    bool background = false;
    bool has_ranges = false;
    std::vector<std::pair<int, int>> ranges;
  };
  using BuildKey = std::pair<std::string, std::string>;
  std::map<BuildKey, ParagraphBuild> paragraphs;
  std::map<std::string, Node*> bodies;
  for (const auto& [owner, shape] : content.shapes) {
    auto* body = owner->First(P, "txBody");
    if (body) bodies[Attr(First(First(owner, P, "nvSpPr"), P, "cNvPr"), "id")] = body;
  }
  if (auto* list = timing->First(P, "bldLst")) {
    for (auto* entry : list->All(P, "bldP")) {
      const auto id = entry->Attr("spid");
      auto& spec = paragraphs[{id, entry->Attr("grpId")}];
      spec.background = Flag(entry, "animBg");
      auto body = bodies.find(id);
      if (entry->Attr("build") != "p" || body == bodies.end()) continue;
      const int level = Units(entry->Attr("bldLvl"), 1, 1, 1, 9);
      int index = 0;
      for (auto* para : body->second->All(A, "p")) {
        if (spec.ranges.empty() || Units(Attr(para->First(A, "pPr"), "lvl"), 1, 0, 0, 8) < level)
          spec.ranges.emplace_back(index, index);
        else spec.ranges.back().second = index;
        ++index;
      }
      if (Flag(entry, "rev")) std::ranges::reverse(spec.ranges);
    }
  }
  auto build_key = [](Node* target) -> BuildKey {
    for (auto* ancestor = target->parent.get(); ancestor; ancestor = ancestor->parent) {
      if (ancestor->Is(P, "cTn") && !ancestor->Attr("grpId").empty())
        return {target->Attr("spid"), ancestor->Attr("grpId")};
    }
    return {target->Attr("spid"), {}};
  };
  std::vector<std::pair<Node*, int>> sequences;
  auto find_sequences = [&](auto&& self, Node* node) -> void {
    if (node->Is(P, "cTn")) {
      const auto type = node->Attr("nodeType");
      if (type == "mainSeq") { sequences.emplace_back(node, 0); return; }
      if (type == "interactiveSeq") {
        const int id = static_cast<int>(sequences.size()) + 1;
        bool bound = false;
        if (auto* start = node->First(P, "stCondLst")) {
          for (auto* cond : start->All(P, "cond")) {
            if (cond->Attr("evt") != "onClick") continue;
            auto* target = First(First(cond, P, "tgtEl"), P, "spTgt");
            auto it = targets.find(Attr(target, "spid"));
            if (it == targets.end()) continue;
            int delay = 0;
            if (!cond->Attr("delay").empty() && (!base::StringToInt(cond->Attr("delay"), &delay) || delay < 0)) continue;
            for (int shape : it->second) {
              auto entry = build.triggers[shape].try_emplace(id, delay).first;
              entry->second = std::min(entry->second, delay);
            }
            bound = true;
          }
        }
        if (bound) {
          auto& sequence = build.interactive[id];
          sequence.restart = node->Attr("restart") != "never";
          sequence.wait_for_end = node->Attr("restart") == "whenNotActive";
          sequences.emplace_back(node, id);
        }
        return;
      }
    }
    for (const auto& child : node->children) self(self, child.get());
  };
  find_sequences(find_sequences, timing);
  // Explicit targets already encode the order and click count for this build.
  if (!paragraphs.empty()) {
    std::vector<Node*> pending{timing};
    while (!pending.empty()) {
      auto* node = pending.back();
      pending.pop_back();
      if (node->Is(P, "spTgt") && node->First(P, "txEl")) {
        auto it = paragraphs.find(build_key(node));
        if (it != paragraphs.end()) it->second.has_ranges = true;
      }
      for (const auto& child : node->children) pending.push_back(child.get());
    }
  }
  for (auto [sequence_node, sequence_id] : sequences) {
    auto* owner_sequence = sequence_node->parent.get();
    if (owner_sequence && owner_sequence->Is(P, "seq")) {
      using Build = OfficeDocument::SlideBuild;
      auto conditions = [&](const char* tag) -> Build::Conditions {
        auto* list = owner_sequence->First(P, tag);
        if (!list) return {};
        std::vector<Build::NavigationCondition> result;
        for (auto* cond : list->All(P, "cond")) {
          const auto name = cond->Attr("evt");
          Build::Event event;
          if (name == "onNext") event = Build::Event::kNext;
          else if (name == "onPrev") event = Build::Event::kPrevious;
          else if (name == "onClick") event = Build::Event::kClick;
          else if (name.empty()) event = Build::Event::kTime;
          else continue;
          int delay = 0;
          if (!cond->Attr("delay").empty() && (!base::StringToInt(cond->Attr("delay"), &delay) || delay < 0)) continue;
          if (cond->First(P, "tn") || cond->First(P, "rtn")) continue;
          auto* target = cond->First(P, "tgtEl");
          if (!target || target->First(P, "sldTgt")) result.push_back({event, -1, delay});
          else if (auto* shape = target->First(P, "spTgt"); shape && event != Build::Event::kTime) {
            if (std::ranges::any_of(shape->children, [](const auto& child) { return !child->name.empty(); })) continue;
            auto found = targets.find(shape->Attr("spid"));
            if (found == targets.end()) continue;
            for (int id : found->second) {
              result.push_back({event, id, delay});
              build.has_shape_conditions = true;
            }
          }
        }
        return result;
      };
      build.advance[sequence_id] = {Flag(owner_sequence, "concurrent"), owner_sequence->Attr("nextAc") == "seek",
                                    conditions("prevCondLst"), conditions("nextCondLst")};
    }
    auto* children = sequence_node->First(P, "childTnLst");
    if (!children) continue;
    int& steps = sequence_id ? build.interactive.at(sequence_id).steps : build.steps;
    for (const auto& group : children->children) {
      auto* node = group->First(P, "cTn");
      if (!node) continue;
      bool automatic = false;
      int group_delay = 0;
      if (auto* start = node->First(P, "stCondLst")) {
        for (auto* cond : start->All(P, "cond"))
          if (cond->Attr("evt") == "onBegin" && Attr(First(cond, P, "tn"), "val") == sequence_node->Attr("id")) {
            int delay = Units(cond->Attr("delay"), 1, 0, 0, INT_MAX);
            group_delay = automatic ? std::min(group_delay, delay) : delay;
            automatic = true;
          }
      }
      const int step = automatic ? (sequence_id ? 1 : 0) : steps + 1;
      // Resolve the local timeline within one click. Parallel siblings share a
      // start time, sequential siblings begin after the preceding node ends.
      std::map<Node*, int> starts;
      std::map<Node*, SlideClock> clocks;
      auto schedule = [&](auto&& self, Node* common, int start) -> int {
        starts[common] = start;
        auto* children = First(common, P, "childTnLst");
        int end = start, previous_start = start, previous_end = start;
        const bool sequence = common->parent && common->parent->Is(P, "seq");
        const bool exclusive = common->parent && common->parent->Is(P, "excl");
        Node* previous_child = nullptr;
        if (children) for (const auto& item : children->children) {
          auto* child = First(item.get(), P, "cTn");
          if (!child) child = First(First(item.get(), P, "cBhvr"), P, "cTn");
          if (!child) continue;
          auto type = child->Attr("nodeType");
          int delay = 0;
          if (auto* list = First(child, P, "stCondLst")) {
            std::optional<int> earliest;
            for (auto* condition : list->All(P, "cond")) {
              int ms;
              if (condition->Attr("evt").empty() && base::StringToInt(condition->Attr("delay"), &ms) && ms >= 0)
                earliest = std::min(earliest.value_or(ms), ms);
            }
            delay = earliest.value_or(0);
          }
          int origin = start;
          if (type == "afterEffect") origin = previous_end;
          else if ((type == "afterGroup" && !delay) || sequence) origin = end;
          else if (type == "withEffect") origin = previous_start;
          previous_start = base::ClampAdd(origin, delay);
          if (previous_child && (sequence || exclusive))
            clocks.at(previous_child).next_sibling_ms = previous_start - starts.at(previous_child);
          previous_child = child;
          previous_end = self(self, child, previous_start);
          end = std::max(end, previous_end);
        }
        int duration;
        if (!base::StringToInt(common->Attr("dur"), &duration) || duration < 0) duration = end - start;
        auto clock = ReadClock(common, duration);
        clocks.emplace(common, clock);
        return base::ClampAdd(start, clock.active);
      };
      schedule(schedule, node, group_delay);
      auto bind_timing = [&](Node* leaf, OfficeDocument::SlideEffect& effect) {
        if (!starts.contains(leaf)) return;
        effect.behavior_start_ms = effect.start_ms = starts.at(leaf);
        std::vector<Node*> chain;
        for (auto* ancestor = leaf; ancestor; ancestor = ancestor->parent.get())
          if (clocks.contains(ancestor)) chain.push_back(ancestor);
        std::ranges::reverse(chain);
        auto first = std::ranges::find_if(chain, [&](Node* part) {
          const auto& clock = clocks.at(part);
          return clock.reverse || clock.active != clock.simple || clock.accel || clock.decel;
        });
        // Fill is scoped to the parent's lifetime. Include its clocks even
        // when they do not retime the child, so an inactive parent releases it.
        if (effect.visibility.has_value() || std::ranges::any_of(chain, [&](Node* part) {
              return clocks.at(part).fill != SlideClock::kUnspecified;
            })) first = chain.begin();
        if (first == chain.end()) return;
        effect.freeze_until_next_cue = clocks.at(chain.front()).fill == SlideClock::kFreeze &&
            owner_sequence && (owner_sequence->Is(P, "seq") || owner_sequence->Is(P, "excl"));
        auto mapping = std::make_shared<std::vector<SlideClock>>();
        effect.start_ms = starts.at(*first);
        int parent_start = effect.start_ms;
        for (; first != chain.end(); ++first) {
          auto clock = clocks.at(*first);
          const int start = starts.at(*first);
          clock.offset = start - parent_start;
          mapping->push_back(clock);
          parent_start = start;
        }
        effect.clocks = std::move(mapping);
      };
      std::map<std::tuple<int, int, int, int, int, bool, size_t>, OfficeDocument::SlideEffect> effects;
      size_t serial = 0;
      auto collect = [&](auto&& self, Node* item, bool visibility_effect, OfficeDocument::SlideEffect effect) -> void {
        if (item->Is(P, "anim") || item->Is(P, "animMotion")) {
          if (item->Is(P, "animMotion")) ReadMotionPath(item, page, effect);
          else ReadPositionAnimation(item, effect);
          if (effect.travel_ms) {
            auto it = starts.find(First(First(item, P, "cBhvr"), P, "cTn"));
            if (it != starts.end()) effect.start_ms = it->second;
          }
        }
        if (item->Is(P, "animClr")) {
          effect.color = ReadColorAnimation(item, content.colors);
          if (!effect.color) return;
        }
        if (item->Is(P, "animScale")) {
          auto point = [&](const char* key) -> std::optional<gfx::PointF> {
            auto* value = item->First(P, key);
            if (!value) return {};
            const double x = DrawingPercent(value->Attr("x"), NAN, -21475, 21475);
            const double y = DrawingPercent(value->Attr("y"), NAN, -21475, 21475);
            if (!std::isfinite(x) || !std::isfinite(y)) return {};
            return gfx::PointF(x, y);
          };
          const auto from = point("from"), to = point("to"), by = point("by");
          auto* behavior = item->First(P, "cBhvr");
          auto* timing = First(behavior, P, "cTn");
          auto* names = First(behavior, P, "attrNameLst");
          bool x = false, y = false;
          if (names) for (auto* name : names->All(P, "attrName")) {
            x |= name->Value() == "ScaleX";
            y |= name->Value() == "ScaleY";
          }
          int duration;
          if (x && y && (to || by) && base::StringToInt(Attr(timing, "dur"), &duration) && duration > 0) {
            const auto start = from.value_or(to ? gfx::PointF() : gfx::PointF(1, 1));
            const auto finish = to ? *to : gfx::PointF(start.x() * by->x(), start.y() * by->y());
            effect.scale = OfficeDocument::SlideEffect::Scale{start, finish, duration};
            if (auto it = starts.find(timing); it != starts.end()) effect.start_ms = it->second;
          }
        }
        if (item->Is(P, "animRot")) {
          OfficeDocument::SlideEffect::Rotation rotation;
          auto angle = [&](const char* attribute) -> std::optional<double> {
            int value;
            if (!base::StringToInt(item->Attr(attribute), &value)) return {};
            return value / 60000.;
          };
          rotation.from = angle("from");
          rotation.to = angle("to");
          auto by = angle("by");
          auto* timing = First(item->First(P, "cBhvr"), P, "cTn");
          if ((rotation.to || by) && base::StringToInt(Attr(timing, "dur"), &rotation.duration) && rotation.duration > 0) {
            rotation.by = by.value_or(0);
            effect.rotation = rotation;
            if (auto it = starts.find(timing); it != starts.end()) effect.start_ms = it->second;
          }
        }
        if (item->Is(P, "set")) {
          auto* attributes = First(item->First(P, "cBhvr"), P, "attrNameLst");
          if (attributes && std::ranges::any_of(attributes->All(P, "attrName"), [](Node* name) {
                return name->Value() == "style.visibility";
              })) {
            const auto value = Attr(First(item->First(P, "to"), P, "strVal"), "val");
            if (value == "visible" || value == "hidden") effect.visibility = value == "visible";
          }
        }
        if (item->Is(P, "cTn") && !item->Attr("presetClass").empty()) {
          effect.exit = item->Attr("presetClass") == "exit";
          visibility_effect = effect.exit || item->Attr("presetClass") == "entr";
          if (auto it = starts.find(item); it != starts.end()) effect.start_ms = it->second;
        }
        if (item->Is(P, "animEffect") && (item->Attr("transition") == "in" || item->Attr("transition") == "out")) {
          effect.exit = item->Attr("transition") == "out";
          visibility_effect = true;
          auto* timing = First(item->First(P, "cBhvr"), P, "cTn");
          int duration;
          if (base::StringToInt(Attr(timing, "dur"), &duration) && duration > 0) {
            const auto filter = item->Attr("filter");
            using Wipe = OfficeDocument::SlideEffect::Wipe;
            if (filter == "fade") effect.fade_ms = duration;
            else if (filter == "wipe(left)") effect.wipe = Wipe::kLeft;
            else if (filter == "wipe(right)") effect.wipe = Wipe::kRight;
            else if (filter == "wipe(up)") effect.wipe = Wipe::kUp;
            else if (filter == "wipe(down)") effect.wipe = Wipe::kDown;
            if (effect.wipe != Wipe::kNone) effect.wipe_ms = duration;
            if (auto it = starts.find(timing); it != starts.end()) effect.start_ms = it->second;
          }
        }
        if ((effect.visibility.has_value() || visibility_effect || effect.travel_ms || effect.color || effect.rotation || effect.scale) && item->Is(P, "spTgt")) {
          auto* behavior = item->parent ? item->parent->parent.get() : nullptr;
          // A start condition can target a different shape than the behavior.
          if (!behavior || !behavior->Is(P, "cBhvr")) return;
          bind_timing(behavior->First(P, "cTn"), effect);
          effect.motion_only = !visibility_effect;
          auto shapes = targets.find(item->Attr("spid"));
          if (shapes == targets.end()) return;
          if (effect.rotation || effect.scale) {
            auto origin = content.rotation_origins.find(target_nodes.at(shapes->first));
            if (origin != content.rotation_origins.end()) {
              effect.transform_center = origin->second.first;
              effect.shape_angle = origin->second.second;
            }
          }
          int first = -1, last = -1;
          bool characters = false;
          if (auto* text = item->First(P, "txEl")) {
            auto* range = text->First(P, "pRg");
            if (!range) {
              range = text->First(P, "charRg");
              if (!effect.color || effect.color->target != OfficeDocument::SlideEffect::ColorAnimation::Target::kText) return;
              characters = true;
            }
            if (!range || !base::StringToInt(range->Attr("st"), &first) ||
                !base::StringToInt(range->Attr("end"), &last) || first < 0 || last < first || (characters && first == last)) return;
          }
          auto add = [&](int shape, int from, int to, int click) {
            auto [it, added] = effects.try_emplace({shape, from, to, click, effect.start_ms, effect.exit,
                                                  effect.clocks || effect.color || effect.wipe_ms || effect.visibility.has_value() || effect.rotation || effect.scale ? ++serial : 0}, effect);
            auto& target = it->second;
            target.fade_ms = std::max(target.fade_ms, effect.fade_ms);
            target.travel_ms = std::max(target.travel_ms, effect.travel_ms);
            target.motion_only &= effect.motion_only;
            if (effect.x) target.x = effect.x;
            if (effect.y) target.y = effect.y;
          };
          auto group = paragraphs.find(build_key(item));
          for (int shape : shapes->second) {
            if (characters) {
              if (text_spans.empty()) index_text();
              auto spans = text_spans.find(shape);
              if (spans == text_spans.end() || static_cast<size_t>(last) > spans->second.back().end) continue;
              // PowerPoint charRg ends just past the last character, unlike pRg.
              for (const auto& span : spans->second) {
                if (span.first >= static_cast<size_t>(last)) break;
                const size_t begin = std::max(span.first, static_cast<size_t>(first));
                const size_t end = std::min(span.end, static_cast<size_t>(last));
                if (begin >= end) continue;
                effect.text_range = gfx::Range(begin - span.first, end - span.first);
                add(shape, span.paragraph, span.paragraph, 0);
              }
              continue;
            }
            if (item->First(P, "bg")) {
              add(shape, OfficeDocument::kShapeBackground, OfficeDocument::kShapeBackground, 0);
              continue;
            }
            if (group == paragraphs.end()) { add(shape, first, last, 0); continue; }
            const auto& spec = group->second;
            if (spec.background) add(shape, OfficeDocument::kShapeBackground, OfficeDocument::kShapeBackground, 0);
            if (first >= 0) add(shape, first, last, 0);
            else if (!spec.has_ranges) {
              if (spec.ranges.empty()) add(shape, 0, INT_MAX, 0);
              else {
                int click = 0;
                for (const auto& [from, to] : spec.ranges) add(shape, from, to, click++);
              }
            }
          }
          return;
        }
        for (const auto& child : item->children) self(self, child.get(), visibility_effect, effect);
      };
      collect(collect, node, false, {});
      for (const auto& [key, effect] : effects) {
        auto [shape, first, last, offset, start_ms, exit, behavior] = key;
        int click = base::ClampAdd(step, offset);
        build.animations.push_back({shape, first, last, click, effect, sequence_id});
        steps = std::max(steps, click);
      }
    }
  }
}

void ApplyTextDirection(Node* properties, Block& block) {
  const auto vertical = Attr(properties, "vert");
  if (vertical == "horz") block.slide_direction = Block::TextDirection::kHorizontal;
  else if (vertical == "vert") block.slide_direction = Block::TextDirection::kClockwise;
  else if (vertical == "vert270") block.slide_direction = Block::TextDirection::kCounterclockwise;
  else if (vertical == "eaVert") block.slide_direction = Block::TextDirection::kEastAsian;
  else if (!vertical.empty()) block.slide_direction = Block::TextDirection::kOther;
}

void SlideParagraphStyle(const SlideLayout& layout, const SlideContent& content, Node* paragraph, Node* shape, Block& block, TextLanguage& language) {
  const auto& colors = content.colors;
  block.mark.drawing_text = true;
  block.default_tab = 96;
  block.hang_punctuation = true;
  auto* shape_font = First(First(shape, P, "style"), A, "fontRef");
  ThemeFontReference(shape_font, block.mark);
  block.mark.rgb = colors.Resolve(shape_font);
  if (!block.mark.rgb) block.mark.rgb = colors.DefaultColor("tx1", 0);
  auto* props = paragraph->First(A, "pPr");
  const int level = Units(Attr(props, "lvl"), 1, 0, 0, 8);
  const auto level_tag = "lvl" + base::NumberToString(level + 1) + "pPr";
  Node* bullet = nullptr;
  const Relationships* owner_links = layout.default_links;
  const Relationships* bullet_links = nullptr;
  std::string bullet_font;
  auto apply = [&](Node* p) {
    if (!p) return;
    if (auto align = Attr(p, "fontAlgn"); !align.empty()) block.slide_font_alignment = std::move(align);
    if (!Attr(p, "eaLnBrk").empty()) block.relax_east_asian_breaks = !Flag(p, "eaLnBrk");
    if (!Attr(p, "latinLnBrk").empty()) block.break_latin_words = Flag(p, "latinLnBrk");
    if (!Attr(p, "hangingPunct").empty()) block.hang_punctuation = Flag(p, "hangingPunct");
    if (!Attr(p, "rtl").empty()) block.slide_rtl = Flag(p, "rtl");
    block.default_tab = Units(Attr(p, "defTabSz"), 9525, block.default_tab, 1, 32000);
    if (auto* stops = p->First(A, "tabLst")) {
      block.tabs.clear();
      using Tab = ParagraphFormat::TabStop;
      for (auto* stop : stops->All(A, "tab")) {
        int emu;
        if (!base::StringToInt(stop->Attr("pos"), &emu)) continue;
        auto align = stop->Attr("algn");
        block.tabs[base::ClampRound(emu / 635.)] = {align == "ctr" ? Tab::kCenter :
            align == "r" ? Tab::kEnd : align == "dec" ? Tab::kDecimal : Tab::kStart};
      }
    }
    block.right_indent = Units(Attr(p, "marR"), 9525, block.right_indent, 0, 32000);
    block.left_indent = Units(Attr(p, "marL"), 9525, block.left_indent, 0, 32000);
    block.first_indent = Units(Attr(p, "indent"), 9525, block.first_indent, -32000, 32000);
    for (const auto& child : p->children) {
      if (child->Is(A, "buNone") || child->Is(A, "buChar") || child->Is(A, "buAutoNum") ||
          child->Is(A, "buBlip")) {
        bullet = child.get();
        bullet_links = owner_links;
      }
      if (child->Is(A, "buFont")) bullet_font = child->Attr("typeface");
      if (child->Is(A, "buFontTx")) bullet_font.clear();
      if (child->Is(A, "buClr")) block.slide_bullet_color = colors.Resolve(child.get());
      if (child->Is(A, "buClrTx")) block.slide_bullet_color.reset();
      if (child->Is(A, "buSzTx") || child->Is(A, "buSzPts") || child->Is(A, "buSzPct")) {
        block.slide_bullet_pixels = child->Is(A, "buSzPts") ? Units(child->Attr("val"), 75, 0, 1, 512) : 0;
        block.slide_bullet_scale = child->Is(A, "buSzPct") ? DrawingPercent(child->Attr("val"), 1, .25, 4) : 1;
      }
    }
    auto read_spacing = [&](const char* tag, Block::SlideSpacing& result) {
      auto* property = First(p, A, tag);
      if (auto* percent = First(property, A, "spcPct"))
        result = {DrawingPercent(Attr(percent, "val"), 0, 0, 1000), true};
      else if (auto* points = First(property, A, "spcPts"))
        result = {static_cast<double>(Units(Attr(points, "val"), 75, 0, 0, 32000)), false};
    };
    read_spacing("spcBef", block.slide_before);
    read_spacing("spcAft", block.slide_after);
    auto* spacing = First(p, A, "lnSpc");
    if (auto* percent = First(spacing, A, "spcPct")) {
      block.line_rule = ParagraphFormat::LineRule::kAuto;
      block.line = base::ClampRound(240 * DrawingPercent(Attr(percent, "val"), 1, 0, 1000));
    } else if (auto* points = First(spacing, A, "spcPts")) {
      block.line_rule = ParagraphFormat::LineRule::kExact;
      block.line = Units(Attr(points, "val"), 5, 0, 0, 3200000);
    }
    auto align = Attr(p, "algn");
    if (!align.empty())
      block.alignment = align == "ctr" ? "center" : align == "r" ? "right" : align == "l" ? "left" : align == "just" ? "both" : align;
    TextProperties(First(p, A, "defRPr"), colors, block.mark, language);
  };
  auto list = [&](Node* node) {
    apply(First(node, A, "defPPr"));
    apply(First(node, A, level_tag));
  };
  auto apply_body = [&](Node* body) {
    auto* properties = First(body, A, "bodyPr");
    if (!Attr(properties, "compatLnSpc").empty()) block.slide_compatible_spacing = Flag(properties, "compatLnSpc");
    if (!Attr(properties, "anchorCtr").empty()) block.slide_anchor_center = Flag(properties, "anchorCtr");
    if (!Attr(properties, "upright").empty()) block.slide_upright = Flag(properties, "upright");
    int rotation;
    if (base::StringToInt(Attr(properties, "rot"), &rotation)) block.slide_text_rotation = rotation / 60000.f;
    block.slide_columns = Units(Attr(properties, "numCol"), 1, block.slide_columns, 1, 16);
    block.slide_column_gap = Units(Attr(properties, "spcCol"), 9525, block.slide_column_gap, 0, 100000);
    if (!Attr(properties, "rtlCol").empty()) block.slide_rtl_columns = Flag(properties, "rtlCol");
    ApplyTextDirection(properties, block);
    const auto wrap = Attr(properties, "wrap");
    if (wrap == "none" || wrap == "square") block.wrap_text_in_shape = wrap == "square";
    if (!Attr(properties, "spcFirstLastPara").empty())
      block.slide_edge_spacing = Flag(properties, "spcFirstLastPara");
    if (auto* fit = First(properties, A, "normAutofit")) {
      block.fit_shape_to_text = false;
      block.slide_font_scale = DrawingPercent(Attr(fit, "fontScale"), 1, .01, 1);
      block.slide_line_reduction = DrawingPercent(Attr(fit, "lnSpcReduction"), 0, 0, 1);
    } else if (First(properties, A, "noAutofit") || First(properties, A, "spAutoFit")) {
      block.fit_shape_to_text = First(properties, A, "spAutoFit") != nullptr;
      block.slide_font_scale = 1;
      block.slide_line_reduction = 0;
    }
    auto inset = [&](const char* key, int inherited) {
      return Units(Attr(properties, key), 9525, inherited, 0, 100000);
    };
    block.slide_insets = gfx::Insets::TLBR(inset("tIns", block.slide_insets.top()),
        inset("lIns", block.slide_insets.left()), inset("bIns", block.slide_insets.bottom()),
        inset("rIns", block.slide_insets.right()));
    auto anchor = Attr(properties, "anchor");
    // MS-OI29500 2.1.1337 excludes just and dist in Office.
    if (anchor == "t") block.cell_alignment = Block::CellAlignment::kTop;
    else if (anchor == "ctr") block.cell_alignment = Block::CellAlignment::kCenter;
    else if (anchor == "b") block.cell_alignment = Block::CellAlignment::kBottom;
  };
  auto placeholder = [&](Node* parent) {
    auto* body = First(parent, P, "txBody");
    apply_body(body);
    list(First(body, A, "lstStyle"));
    if (!body) return;
    for (const auto& child : body->children) {
      if (!child->Is(A, "p")) continue;
      auto* p = child->First(A, "pPr");
      if (Units(Attr(p, "lvl"), 1, 0, 0, 8) == level) { apply(p); break; }
    }
  };
  Node* layout_shape = nullptr;
  std::string type;
  if (auto* ph = Placeholder(shape)) {
    auto found = layout.placeholders.find(Key(ph, false));
    if (found != layout.placeholders.end()) layout_shape = found->second;
    type = ph->Attr("type");
    if (type.empty()) type = layout_shape ? Key(Placeholder(layout_shape), true) : "obj";
  }
  type = MasterPlaceholderType(std::move(type));
  list(layout.defaults);
  owner_links = &layout.master_links;
  list(First(layout.master_styles, P, type == "title" ? "titleStyle" : type == "body" ? "bodyStyle" : "otherStyle"));
  if (auto found = layout.master_placeholders.find(type); found != layout.master_placeholders.end())
    placeholder(found->second);
  // Missing bodyPr attributes use txDef, lnDef, spDef, then the master.
  for (const char* kind : {"spDef", "lnDef", "txDef"})
    apply_body(First(layout.object_defaults, A, kind));
  owner_links = &layout.layout_links;
  placeholder(layout_shape);
  owner_links = &content.links;
  for (Node* region : content.cell_style_parts) {
    Node* text = First(region, A, "tcTxStyle");
    if (!text) continue;
    auto* font = First(text, A, "font");
    auto* ref = First(text, A, "fontRef");
    if (!font) ThemeFontReference(ref, block.mark);
    TextProperties(font, colors, block.mark, language);
    if (auto rgb = colors.Resolve(text)) block.mark.rgb = rgb;
    else if (auto rgb_ref = colors.Resolve(ref)) block.mark.rgb = rgb_ref;
    for (auto [attribute, western, complex] : {std::tuple{"b", &Run::bold, &Run::complex_bold},
                                              {"i", &Run::italic, &Run::complex_italic}}) {
      const auto value = text->Attr(attribute);
      if (value == "on" || value == "off")
        block.mark.*western = block.mark.*complex = value == "on";
    }
  }
  apply_body(paragraph->parent);
  list(First(paragraph->parent, A, "lstStyle"));
  apply(props);
  block.level = level;
  block.list_marker = block.mark;
  if (!bullet_font.empty()) block.list_marker.family = bullet_font;
  if (bullet && bullet->Is(A, "buAutoNum")) {
    block.slide_numbering = bullet->Attr("type");
    block.slide_start = Units(bullet->Attr("startAt"), 1, 1, 1, 32767);
    block.slide_restart = bullet->parent == props && !bullet->Attr("startAt").empty();
  } else if (bullet && bullet->Is(A, "buChar")) {
    block.list_marker.text = base::UTF8ToUTF16(bullet->Attr("char"));
  } else if (bullet && bullet->Is(A, "buBlip") && bullet_links) {
    const auto id = Attr(First(bullet, A, "blip"), "embed", Ns::kOfficeRel);
    auto image = bullet_links->find(id);
    if (image != bullet_links->end() && !image->second.external && image->second.Is("image")) {
      const int size = std::max(1, block.slide_bullet_pixels ? block.slide_bullet_pixels : block.mark.size);
      block.slide_bullet_image = InlinePicture{image->second.target, gfx::Size(size, size), {}};
    }
  }
}

void Place(Model& model, SlideContent& content, Node* owner, const Placement& rect,
           const gfx::Transform& parent, Block& block) {
  auto matrix = parent * rect.matrix;
  // Group coordinates can be arbitrary drawing units. Lay out the native
  // text box at its slide size before applying orientation and shear.
  const double width = rect.size.width() * std::hypot(matrix.rc(0, 0), matrix.rc(1, 0));
  const double height = rect.size.height() * std::hypot(matrix.rc(0, 1), matrix.rc(1, 1));
  if (width > 0 && width <= 100000 && height > 0 && height <= 100000 &&
      std::abs(matrix.rc(0, 3)) <= 100000 && std::abs(matrix.rc(1, 3)) <= 100000) {
    block.bounds = gfx::Rect(std::max(1, base::ClampRound(width)), std::max(1, base::ClampRound(height)));
    auto [entry, inserted] = content.shapes.try_emplace(owner, model.doc->slide_transforms.size());
    if (inserted) {
      int angle = 0;
      base::StringToInt(Attr(rect.transform, "rot"), &angle);
      content.rotation_origins.emplace(owner, std::pair(matrix.MapPoint(gfx::PointF(rect.size.width() / 2, rect.size.height() / 2)), angle / 60000.));
      matrix.Scale(rect.size.width() / block.bounds.width(), rect.size.height() / block.bounds.height());
      model.doc->slide_transforms.push_back(matrix);
    }
    block.shape = entry->second;
    if (inserted && owner->Is(P, "sp") && rect.transform && !content.fixed_objects)
      content.site_geometry.emplace(block.shape, SlideContent::SiteGeometry{owner, block.bounds.size(), rect, parent});
    if (owner->Is(P, "sp") || owner->Is(A, "tc")) {
      // Text-box coordinates are scaled by the containing group along with
      // the rectangle. The view has already absorbed that scale into its size.
      const auto insets = block.slide_insets;
      auto scale = [](int inset, double factor) {
        return base::ClampRound(std::min(100000., inset * factor));
      };
      const double sx = width / rect.size.width(), sy = height / rect.size.height();
      block.slide_column_gap = scale(block.slide_column_gap, sx);
      block.slide_insets = gfx::Insets::TLBR(scale(insets.top(), sy), scale(insets.left(), sx),
                                            scale(insets.bottom(), sy), scale(insets.right(), sx));
    }
  }
}

std::string SlideLinkTarget(Node* link, const Relationships& links) {
  if (!link) return {};
  const auto action = Attr(link, "action");
  if (action.empty()) {
    auto rel = links.find(link->Attr("id", Ns::kOfficeRel));
    if (rel != links.end() && rel->second.external && rel->second.type.ends_with("/hyperlink"))
      return ExternalOfficeLink(rel->second.target);
  }
  if (action == "ppaction://hlinksldjump") {
    auto rel = links.find(link->Attr("id", Ns::kOfficeRel));
    if (rel != links.end() && rel->second.Is("slide")) return rel->second.target;
  }
  constexpr std::string_view custom = "ppaction://customshow?id=";
  if (action.starts_with(custom)) {
    auto id = std::string_view(action).substr(custom.size());
    if (id.ends_with("&return=true")) id.remove_suffix(std::string_view("&return=true").size());
    unsigned number;
    if (base::StringToUint(id, &number)) return action;
  }
  constexpr std::string_view prefix = "ppaction://hlinkshowjump?jump=";
  if (action.starts_with(prefix)) {
    auto target = std::string_view(action).substr(prefix.size());
    size_t page;
    if (!target.empty() && target.find_first_not_of("0123456789") == target.npos &&
        base::StringToSizeT(target, &page) && page > 0) return action;
    if (target == "firstslide" || target == "lastslide" || target == "nextslide" ||
        target == "previousslide" || target == "lastslideviewed" || target == "endshow") return action;
  }
  return {};
}

std::optional<WordShading> SlidePattern(Node* node, const SlideColors& colors, std::optional<uint32_t> placeholder = {}) {
  if (!node) return {};
  WordShading result;
  const auto name = node->Attr("prst");
  result.foreground = colors.Resolve(First(node, A, "fgClr"), true, placeholder).value_or(SK_ColorBLACK);
  result.background = colors.Resolve(First(node, A, "bgClr"), true, placeholder).value_or(SK_ColorWHITE);
  result.coverage = 1;
  if (name.starts_with("pct")) {
    if (!base::StringToInt(name.substr(3), &result.coverage) || result.coverage < 0 || result.coverage > 100) return {};
    result.pattern = WordShading::kPercent;
  } else if (name == "cross") result.pattern = WordShading::kCross;
  else if (name == "diagCross") result.pattern = WordShading::kDiagonalCross;
  else {
    if (name.starts_with("dk") || name.starts_with("wd")) result.coverage = 3;
    if (name.ends_with("DnDiag")) result.pattern = WordShading::kDown;
    else if (name.ends_with("UpDiag")) result.pattern = WordShading::kUp;
    else if (name == "horz" || name.ends_with("Horz")) result.pattern = WordShading::kHorizontal;
    else if (name == "vert" || name.ends_with("Vert")) result.pattern = WordShading::kVertical;
    else return {};
  }
  return result;
}

struct GroupPaint {
  std::optional<WordShading> pattern;
  std::optional<uint32_t> color;
  std::shared_ptr<const SlideGradient> gradient;
  gfx::SizeF extent;
  gfx::Transform to_slide;
};

std::optional<uint32_t> LineColor(Node* line, const SlideColors& colors, std::optional<uint32_t> placeholder,
                                  std::optional<uint32_t> fallback) {
  if (First(line, A, "noFill")) return {};
  if (auto value = colors.Resolve(First(line, A, "solidFill"), true, placeholder)) return value;
  return fallback;
}

constexpr auto C = Ns::kChart;

constexpr std::string_view kDiagramShape = "http://schemas.microsoft.com/office/drawing/2008/diagram";

Node* DiagramChild(Node* node, std::string_view local) {
  if (node) for (const auto& child : node->children)
    if (child->uri == kDiagramShape && child->Local() == local) return child.get();
  return nullptr;
}

struct DiagramText {
  std::string data_path, drawing_path;
  std::map<std::string, Node*> bodies;
};

// A saved diagramDrawing is optional. Lay out semantic nodes as an ordered
// outline when the producer supplied the data model without a drawing cache.
Node* DiagramOutline(Model& model, Node* data, gfx::SizeF size) {
  auto child = [&](Node* owner, std::string_view name) -> Node* {
    if (owner) for (const auto& item : owner->children)
      if (item->uri == data->uri && item->Local() == name) return item.get();
    return nullptr;
  };
  auto* points = child(data, "ptLst");
  if (!points || size.IsEmpty() || model.diagram_nodes >= kMaxDocumentBlocks || points->children.size() > kMaxDocumentBlocks) return nullptr;
  std::map<std::string, Node*> nodes;
  std::vector<std::string> order;
  for (const auto& point : points->children) {
    const auto type = point->Attr("type"), id = point->Attr("modelId");
    if (point->Local() != "pt" || id.empty() || (!type.empty() && type != "node" && type != "doc" && type != "asst")) continue;
    if (nodes.emplace(id, point.get()).second) order.push_back(id);
  }
  std::map<std::string, std::vector<std::pair<unsigned, std::string>>> children;
  std::set<std::string> parented;
  if (auto* connections = child(data, "cxnLst")) {
    for (const auto& edge : connections->children) {
      const auto type = edge->Attr("type"), from = edge->Attr("srcId"), to = edge->Attr("destId");
      if ((!type.empty() && type != "parOf") || !nodes.contains(from) || !nodes.contains(to) || !parented.insert(to).second) continue;
      unsigned index = 0;
      base::StringToUint(edge->Attr("srcOrd"), &index);
      children[from].emplace_back(index, to);
    }
  }
  for (auto& [id, edges] : children) std::stable_sort(edges.begin(), edges.end(),
      [](const auto& left, const auto& right) { return left.first < right.first; });
  std::vector<std::pair<std::string, int>> pending;
  for (auto it = order.rbegin(); it != order.rend(); ++it)
    if (!parented.contains(*it)) pending.emplace_back(*it, 0);
  std::vector<std::pair<Node*, int>> rows;
  while (!pending.empty()) {
    auto [id, depth] = std::move(pending.back());
    pending.pop_back();
    auto* point = nodes.at(id);
    if (auto* body = child(point, "t"); body && point->Attr("type") != "doc" && body->First(A, "p")) {
      rows.emplace_back(body, depth);
      ++depth;
    }
    auto it = children.find(id);
    if (it != children.end()) for (auto e = it->second.rbegin(); e != it->second.rend(); ++e)
      pending.emplace_back(e->second, depth);
  }
  if (rows.empty()) return nullptr;
  auto tree = std::make_unique<Node>();
  tree->name = "dsp:spTree";
  tree->uri = kDiagramShape;
  const double height = size.height() / rows.size();
  for (size_t i = 0; i < rows.size(); ++i) {
    auto [source, depth] = rows[i];
    auto* shape = tree->Add("sp");
    auto* props = shape->Add("spPr");
    auto* transform = props->Add("xfrm");
    transform->name = "a:xfrm";
    transform->uri = source->First(A, "p")->uri;
    const double left = std::min(size.width() * .6, depth * std::min(22., size.width() * .08));
    auto* offset = transform->Add("off");
    offset->SetAttr("x", base::NumberToString(base::ClampRound(left * 9525)));
    offset->SetAttr("y", base::NumberToString(base::ClampRound(i * height * 9525)));
    auto* extent = transform->Add("ext");
    extent->SetAttr("cx", base::NumberToString(base::ClampRound((size.width() - left) * 9525)));
    extent->SetAttr("cy", base::NumberToString(std::max(1, base::ClampRound(height * 9525))));
    auto body = source->Clone();
    body->uri = kDiagramShape;
    body->name = "dsp:txBody";
    shape->Insert(std::move(body));
  }
  auto* result = tree.get();
  model.diagram_shapes.push_back(std::move(tree));
  return result;
}

Node* DiagramTree(Model& model, const Relationships& links, Node* ids, gfx::SizeF size, DiagramText* text = nullptr) {
  auto data = links.find(ids->Attr("dm", Ns::kOfficeRel));
  if (data == links.end() || !data->second.Is("diagramData")) return nullptr;
  auto* root = model.package->Part(data->second.target);
  if (!root || root->Local() != "dataModel" || root->uri != ids->uri) return nullptr;
  for (const auto& list : root->children) {
    if (list->Local() != "extLst" || list->uri != root->uri) continue;
    for (const auto& ext : list->children) {
      auto* meta = DiagramChild(ext.get(), "dataModelExt");
      if (!meta) continue;
      auto drawing = links.find(meta->Attr("relId"));
      if (drawing == links.end() || drawing->second.external ||
          drawing->second.type != "http://schemas.microsoft.com/office/2007/relationships/diagramDrawing") continue;
      auto* saved = model.package->Part(drawing->second.target);
      if (!saved || saved->uri != kDiagramShape || saved->Local() != "drawing") continue;
      auto* tree = DiagramChild(saved, "spTree");
      if (!tree || (!DiagramChild(tree, "sp") && !DiagramChild(tree, "grpSp"))) continue;
      if (text) {
        text->data_path = data->second.target;
        text->drawing_path = drawing->second.target;
        std::map<std::string, Node*> points;
        std::map<std::string, std::vector<std::string>> presentations;
        for (const auto& collection : root->children) {
          if (collection->uri != root->uri) continue;
          for (const auto& item : collection->children) {
            if (item->uri != root->uri) continue;
            if (collection->Local() == "ptLst" && item->Local() == "pt") {
              for (const auto& child : item->children)
                if (child->uri == root->uri && child->Local() == "t")
                  points.emplace(item->Attr("modelId"), child.get());
            } else if (collection->Local() == "cxnLst" && item->Local() == "cxn" && item->Attr("type") == "presOf") {
              presentations[item->Attr("srcId")].push_back(item->Attr("destId"));
            }
          }
        }
        for (const auto& [id, views] : presentations) {
          auto point = points.find(id);
          if (point != points.end() && views.size() == 1)
            text->bodies.emplace(views.front(), point->second);
        }
      }
      return tree;
    }
  }
  return DiagramOutline(model, root, size);
}

// Diagram shapes reuse DrawingML geometry and text. Project their container names
// for layout. Editable text is bound separately to the drawing and data parts.
std::unique_ptr<Node> ProjectDiagram(Model& model, Node* source, const std::string& presentation_ns) {
  if (model.diagram_nodes >= kMaxDocumentBlocks) return {};
  ++model.diagram_nodes;
  auto result = source->Clone(false);
  if (result->uri == kDiagramShape) {
    result->name = "p:" + std::string(source->Local());
    result->uri = presentation_ns;
  }
  for (const auto& child : source->children) {
    auto copy = ProjectDiagram(model, child.get(), presentation_ns);
    if (!copy) return {};
    result->Insert(std::move(copy));
  }
  return result;
}

// Evaluate guides in shape EMUs, then map each path's viewport into local slide pixels.
using ShapeGuides = std::map<std::string, double, std::less<>>;
double GuideValue(const ShapeGuides& guides, std::string_view key) {
  auto it = guides.find(key);
  if (it != guides.end()) return it->second;
  double n;
  return base::StringToDouble(key, &n) && std::isfinite(n) ? n : std::numeric_limits<double>::quiet_NaN();
}

std::optional<ShapeGuides> ReadGuides(Node* geometry, gfx::SizeF size,
                                      std::string_view adjusted = {}, int adjustment = 0) {
  const double w = size.width() * 9525., h = size.height() * 9525.;
  std::map<std::string, double, std::less<>> guides{{"w", w}, {"h", h}, {"r", w}, {"b", h},
      {"t", 0}, {"l", 0}, {"hc", w / 2}, {"vc", h / 2}, {"ss", std::min(w, h)},
      {"wd2", w / 2}, {"hd2", h / 2}, {"cd2", 10800000}, {"cd4", 5400000}};
  for (int divisor : {2, 3, 4, 5, 6, 8, 10, 12, 16, 32}) {
    auto suffix = base::NumberToString(divisor);
    guides.emplace("wd" + suffix, w / divisor);
    guides.emplace("hd" + suffix, h / divisor);
    guides.emplace("ssd" + suffix, std::min(w, h) / divisor);
  }
  guides.emplace("ls", std::max(w, h));
  guides.emplace("cd8", 2700000.);
  guides.emplace("3cd4", 16200000.);
  guides.emplace("3cd8", 8100000.);
  guides.emplace("5cd8", 13500000.);
  guides.emplace("7cd8", 18900000.);
  auto value = [&](std::string_view key) { return GuideValue(guides, key); };
  constexpr double rad = std::numbers::pi / 10800000.;
  for (auto name : {"avLst", "gdLst"}) {
    auto* list = First(geometry, A, name);
    if (!list) continue;
    for (auto* gd : list->All(A, "gd")) {
      if (guides.size() > 16384) return {};
      if (!adjusted.empty() && list->Is(A, "avLst") && gd->Attr("name") == adjusted) {
        guides[std::string(adjusted)] = adjustment;
        continue;
      }
      auto expression = gd->Attr("fmla");
      auto args = base::SplitStringPiece(expression, " ", base::TRIM_WHITESPACE, base::SPLIT_WANT_NONEMPTY);
      if (args.size() < 2 || args.size() > 4) return {};
      double a = value(args[1]), b = args.size() > 2 ? value(args[2]) : 0, c = args.size() > 3 ? value(args[3]) : 0;
      double n = std::numeric_limits<double>::quiet_NaN();
      auto op = args[0];
      if (op == "val") n = a;
      else if (op == "abs") n = std::abs(a);
      else if (op == "*/" && c) n = a * b / c;
      else if (op == "+-") n = a + b - c;
      else if (op == "+/" && c) n = (a + b) / c;
      else if (op == "?:") n = a > 0 ? b : c;
      else if (op == "pin") n = std::max(a, std::min(b, c));
      else if (op == "min") n = std::min(a, b);
      else if (op == "max") n = std::max(a, b);
      else if (op == "cos") n = a * std::cos(b * rad);
      else if (op == "sin") n = a * std::sin(b * rad);
      else if (op == "sqrt") n = std::sqrt(a);
      else if (op == "at2") n = std::atan2(b, a) / rad;
      else if (op == "cat2") n = a * std::cos(std::atan2(c, b));
      else if (op == "sat2") n = a * std::sin(std::atan2(c, b));
      else if (op == "tan") n = a * std::tan(b * rad);
      else if (op == "mod") n = std::hypot(a, b, c);
      guides[gd->Attr("name")] = n;
    }
  }
  return guides;
}

OfficeDocument::SiteResolver SlideSites(const SlideContent::SiteGeometry& target) {
  auto* props = First(target.shape, P, "spPr");
  auto* custom = First(props, A, "custGeom");
  auto* xfrm = target.placement.transform.get();
  auto rect = Coordinates(xfrm, "off", "ext");
  if (!rect) return {};
  std::shared_ptr<Node> geometry;
  if (custom) {
    if (!First(custom, A, "cxnLst")) return {};
    geometry = custom->Clone(false);
    for (auto tag : {"avLst", "gdLst", "cxnLst"})
      if (auto* list = First(custom, A, tag)) geometry->Insert(list->Clone());
  } else if (Attr(First(props, A, "prstGeom"), "prst") != "rect") return {};
  gfx::Transform orientation;
  Orient(orientation, xfrm);
  return [rect = *rect, parent = target.parent, original = target.size, orientation, geometry]
      (unsigned index, gfx::Size fitted) -> std::optional<gfx::PointF> {
    const gfx::SizeF size(rect.width() * fitted.width() / original.width(), rect.height() * fitted.height() / original.height());
    const float w = size.width(), h = size.height();
    gfx::PointF site;
    if (geometry) {
      auto entries = geometry->First(A, "cxnLst")->All(A, "cxn");
      if (index >= entries.size()) return {};
      auto guides = ReadGuides(geometry.get(), size);
      if (!guides) return {};
      auto* pos = First(entries[index], A, "pos");
      double x = GuideValue(*guides, Attr(pos, "x")), y = GuideValue(*guides, Attr(pos, "y"));
      if (!std::isfinite(x) || !std::isfinite(y)) return {};
      site = gfx::PointF(x / 9525., y / 9525.);
    } else {
      const std::array<gfx::PointF, 4> sites = {{{w/2, 0}, {0, h/2}, {w/2, h}, {w, h/2}}};
      if (index >= sites.size()) return {};
      site = sites[index];
    }
    auto matrix = parent;
    matrix.Translate(rect.x() + w/2, rect.y() + h/2);
    matrix = matrix * orientation;
    matrix.Translate(-w/2, -h/2);
    return matrix.MapPoint(site);
  };
}

std::vector<SlideGeometry::Path> ReadCustomPaths(Node* geometry, gfx::SizeF size, const ShapeGuides& guides) {
  const double w = size.width() * 9525., h = size.height() * 9525.;
  auto value = [&](std::string_view key) { return GuideValue(guides, key); };
  constexpr double rad = std::numbers::pi / 10800000.;
  std::vector<SlideGeometry::Path> result;
  auto* list = First(geometry, A, "pathLst");
  if (!list) return {};
  size_t commands = 0;
  for (auto* item : list->All(A, "path")) {
    const double pw = item->Attr("w").empty() ? w : value(item->Attr("w"));
    const double ph = item->Attr("h").empty() ? h : value(item->Attr("h"));
    if (!(pw > 0 && ph > 0)) return {};
    SkPathBuilder path;
    for (const auto& cmd : item->children) {
      if (cmd->name.starts_with('#')) continue;
      if (++commands > 32768) return {};
      auto pts = cmd->All(A, "pt");
      std::array<SkPoint, 3> pt{};
      if (pts.size() > pt.size()) return {};
      for (size_t i = 0; i < pts.size(); ++i) {
        pt[i] = {static_cast<float>(value(pts[i]->Attr("x"))), static_cast<float>(value(pts[i]->Attr("y")))};
        if (!pt[i].isFinite()) return {};
      }
      if (cmd->Is(A, "moveTo") && pts.size() == 1) path.moveTo(pt[0]);
      else if (cmd->Is(A, "lnTo") && pts.size() == 1) path.lineTo(pt[0]);
      else if (cmd->Is(A, "quadBezTo") && pts.size() == 2) path.quadTo(pt[0], pt[1]);
      else if (cmd->Is(A, "cubicBezTo") && pts.size() == 3) path.cubicTo(pt[0], pt[1], pt[2]);
      else if (cmd->Is(A, "close")) path.close();
      else if (cmd->Is(A, "arcTo")) {
        const double rx = value(cmd->Attr("wR")), ry = value(cmd->Attr("hR"));
        const double start = value(cmd->Attr("stAng")) * rad, sweep = value(cmd->Attr("swAng")) * rad;
        auto last = path.getLastPt();
        if (!last || !std::isfinite(rx + ry + start + sweep) || rx < 0 || ry < 0) return {};
        if (!rx || !ry || !sweep) continue;
        auto param = [&](double angle) { return std::atan2(rx * std::sin(angle), ry * std::cos(angle)); };
        double t = param(start), dt = param(start + sweep) - t;
        if (std::abs(sweep) >= 2 * std::numbers::pi - 1e-12) dt = std::copysign(2 * std::numbers::pi, sweep);
        else if (sweep > 0 && dt < 0) dt += 2 * std::numbers::pi;
        else if (sweep < 0 && dt > 0) dt -= 2 * std::numbers::pi;
        const double cx = last->x() - rx * std::cos(t), cy = last->y() - ry * std::sin(t);
        auto oval = SkRect::MakeLTRB(cx - rx, cy - ry, cx + rx, cy + ry);
        // Skia's arcTo treats an exact full turn as empty.
        const float degrees = t * 180 / std::numbers::pi, half = dt * 90 / std::numbers::pi;
        path.arcTo(oval, degrees, half, false).arcTo(oval, degrees + half, half, false);
      } else return {};
    }
    auto contour = path.detach().makeTransform(SkMatrix::Scale(size.width() / pw, size.height() / ph));
    if (!contour.isFinite()) return {};
    auto stroke = item->Attr("stroke");
    result.push_back({std::move(contour), item->Attr("fill") != "none", stroke != "0" && stroke != "false"});
  }
  return result;
}

std::optional<SlideGeometry::Handle> ReadSingleAxisHandle(Node* geometry, gfx::SizeF size, const ShapeGuides& guides) {
  auto* list = First(geometry, A, "ahLst");
  if (!list || list->All(A, "ahXY").size() != 1 || list->First(A, "ahPolar") || size.IsEmpty()) return {};
  auto* handle = list->First(A, "ahXY");
  auto* pos = handle->First(A, "pos");
  const bool horizontal = !handle->Attr("gdRefX").empty();
  if (horizontal == !handle->Attr("gdRefY").empty()) return {};
  const auto name = handle->Attr(horizontal ? "gdRefX" : "gdRefY");
  auto* adjustments = geometry->First(A, "avLst");
  if (!pos || !adjustments ||
      !std::ranges::any_of(adjustments->All(A, "gd"), [&](Node* guide) { return guide->Attr("name") == name; })) return {};
  const double low = std::ceil(GuideValue(guides, handle->Attr(horizontal ? "minX" : "minY")));
  const double high = std::floor(GuideValue(guides, handle->Attr(horizontal ? "maxX" : "maxY")));
  const double current = GuideValue(guides, name);
  if (!(low >= INT_MIN && low < high && high <= INT_MAX && current >= low && current <= high)) return {};
  auto position = [size, x = pos->Attr("x"), y = pos->Attr("y")](const ShapeGuides& values) {
    return gfx::PointF(GuideValue(values, x) / (size.width() * 9525.), GuideValue(values, y) / (size.height() * 9525.));
  };
  auto start = ReadGuides(geometry, size, name, low), end = ReadGuides(geometry, size, name, high);
  if (!start || !end) return {};
  auto axis = [horizontal, position](const ShapeGuides& values) {
    auto point = position(values);
    return horizontal ? point.x() : point.y();
  };
  const double a = axis(*start), b = axis(*end);
  const auto at = position(guides);
  if (!std::isfinite(a) || !std::isfinite(b) || a == b || !std::isfinite(at.x()) || !std::isfinite(at.y())) return {};
  std::shared_ptr<Node> source = geometry->Clone();
  auto adjustment_at = [source, size, name, axis, a, b, low, high](double target) {
    const double fraction = std::clamp((target - a) / (b - a), 0., 1.);
    int left = static_cast<int>(low), right = static_cast<int>(high);
    int candidate = base::ClampRound(std::lerp(low, high, fraction));
    // Linear guides resolve on the first pass. Pinning and derived guides
    // can move a single-axis handle nonlinearly.
    while (left < right) {
      auto values = ReadGuides(source.get(), size, name, candidate);
      if (!values) break;
      const double actual = axis(*values);
      if (!std::isfinite(actual) || std::abs(actual - target) < .00001) break;
      if ((actual < target) == (a < b)) {
        if (candidate == right) break;
        left = candidate + 1;
      } else {
        if (candidate == left) break;
        right = candidate - 1;
      }
      candidate = left + (int64_t(right) - left) / 2;
    }
    return candidate;
  };
  return SlideGeometry::Handle{base::ClampRound(current), at, horizontal, std::move(adjustment_at),
      [source, size, name, position](int value) -> SlideGeometry::Handle::State {
        auto adjusted = ReadGuides(source.get(), size, name, value);
        if (!adjusted) return {};
        return {position(*adjusted), ReadCustomPaths(source.get(), size, *adjusted)};
      }};
}

bool Paragraphs(Model& model, Node* node, const std::string& path, const SlideLayout& inherited,
                SlideContent& content, gfx::Transform parent = {}, bool editable = true, GroupPaint group = {},
                Node* date_owner = nullptr);

bool ReadDiagramShapes(Model& model, Node* tree, const std::string& presentation_ns, const std::string& path,
                       const SlideLayout& inherited, SlideContent& content, const gfx::Transform& parent, GroupPaint group,
                       const DiagramText* text = nullptr) {
  auto matrix = GroupTransform(First(DiagramChild(tree, "grpSpPr"), A, "xfrm"), parent);
  for (const auto& source : tree->children) {
    if (source->uri == kDiagramShape && source->Local() == "grpSp") {
      if (model.diagram_nodes >= kMaxDocumentBlocks) return true;
      ++model.diagram_nodes;
      if (!ReadDiagramShapes(model, source.get(), presentation_ns, path, inherited, content, matrix, group, text)) return false;
      continue;
    }
    if (source->uri != kDiagramShape || source->Local() != "sp") continue;
    auto shape = ProjectDiagram(model, source.get(), presentation_ns);
    if (!shape) return true;
    std::unique_ptr<Node> text_shape;
    auto* body = shape->First(P, "txBody");
    if (text && body) {
      const auto source_body = text->bodies.find(source->Attr("modelId"));
      auto* cached = DiagramChild(source.get(), "txBody");
      if (source_body != text->bodies.end() && cached) {
        auto paragraphs = body->All(A, "p");
        auto drawing = cached->All(A, "p");
        auto data = source_body->second->All(A, "p");
        auto bind = [](const std::string& path, Node* p) -> std::optional<Binding> {
          Binding binding{path, p};
          for (const auto& run : p->children) {
            if (run->Is(A, "br")) binding.leaves.push_back(run.get());
            else if (run->Is(A, "r") && run->First(A, "t")) binding.leaves.push_back(run->First(A, "t"));
            else if (!run->name.empty() && !run->Is(A, "pPr") && !run->Is(A, "endParaRPr")) return {};
          }
          return binding;
        };
        if (paragraphs.size() == drawing.size() && drawing.size() == data.size()) {
          for (size_t i = 0; i < paragraphs.size(); ++i) {
            auto visual = bind(text->drawing_path, drawing[i]);
            auto semantic = bind(text->data_path, data[i]);
            if (visual && semantic && std::ranges::equal(visual->leaves, semantic->leaves, [](Node* x, Node* y) {
              return x->Local() == y->Local() && x->Value() == y->Value();
            })) model.diagram_paragraphs.emplace(paragraphs[i], std::pair{std::move(*visual), std::move(*semantic)});
          }
        }
      }
    }
    auto* xfrm = shape->First(P, "txXfrm");
    if (body && xfrm && Coordinates(xfrm, "off", "ext")) {
      text_shape = shape->Clone(false);
      if (auto* style = shape->First(P, "style")) text_shape->Insert(style->Clone());
      auto transform = shape->Take(xfrm);
      transform->name = "a:xfrm";
      transform->uri = First(xfrm, A, "off")->uri;
      text_shape->Add("spPr")->Insert(std::move(transform));
      text_shape->Insert(shape->Take(body));
    }
    auto project = [&](std::unique_ptr<Node> part) {
      auto* owner = part.get();
      model.diagram_shapes.push_back(std::move(part));
      return Paragraphs(model, owner, path, inherited, content, matrix, false, group);
    };
    if (!project(std::move(shape)) || (text_shape && !project(std::move(text_shape)))) return false;
  }
  return true;
}

bool Paragraphs(Model& model, Node* node, const std::string& path, const SlideLayout& inherited,
                SlideContent& content, gfx::Transform parent, bool editable, GroupPaint group, Node* date_owner) {
  if (IsAlternate(*node)) {
    if (auto* branch = SelectBranch(*node)) {
      for (const auto& child : branch->children)
        if (!Paragraphs(model, child.get(), path, inherited, content, parent, false, group)) return false;
    }
    return true;
  }
  if (Namespace(node->uri) == P) {
    for (const auto& child : node->children) {
      if (Namespace(child->uri) == P && child->Local().starts_with("nv") &&
          Flag(First(child.get(), P, "cNvPr"), "hidden")) return true;
    }
  }
  Node* date_paragraph = nullptr;
  if (Namespace(node->uri) == P) {
    auto* ph = Placeholder(node);
    if (ph && content.fixed_objects) return true;
    if (ph && node->Is(P, "sp")) {
      auto found = inherited.placeholders.find(Key(ph, false));
      auto* layout_shape = found == inherited.placeholders.end() ? nullptr : found->second;
      auto type = ph->Attr("type");
      if (type.empty()) type = Attr(Placeholder(layout_shape), "type");
      if (type == "dt") {
        if (!inherited.date_placeholder_enabled) return true;
        // Only a date placeholder instantiated on this slide inherits a date.
        // An explicit fixed string or field on the slide always takes precedence.
        auto* body = node->First(P, "txBody");
        if (!body || std::ranges::none_of(body->All(A, "p"), [](Node* para) {
              return para->First(A, "r") || para->First(A, "fld") || para->First(A, "br");
            })) {
          auto master = inherited.master_placeholders.find("dt");
          for (auto* source : {layout_shape, master == inherited.master_placeholders.end() ? nullptr : master->second}) {
            auto* para = First(First(source, P, "txBody"), A, "p");
            auto* field = First(para, A, "fld");
            if (field && base::ToLowerASCII(field->Attr("type")).starts_with("datetime")) {
              date_paragraph = para;
              break;
            }
          }
        }
      }
    }
  }
  if (node->Is(P, "graphicFrame")) {
    auto* data = First(First(node, A, "graphic"), A, "graphicData");
    auto type = Attr(data, "uri");
    if (data && (type == "http://schemas.openxmlformats.org/drawingml/2006/diagram" ||
                 type == "http://purl.oclc.org/ooxml/drawingml/diagram")) {
      auto placement = Bounds(node);
      if (!placement) return true;
      for (const auto& ids : data->children) {
        if (ids->uri != type || ids->Local() != "relIds") continue;
        DiagramText text;
        auto* writable = editable && !content.fixed_objects && !model.package->signed_package ? &text : nullptr;
        auto* tree = DiagramTree(model, content.links, ids.get(), placement->size, writable);
        if (!tree) continue;
        auto matrix = parent * placement->matrix;
        if (!ReadDiagramShapes(model, tree, node->uri, path, inherited, content, matrix, group, writable)) return false;
      }
      return true;
    }
    if (auto* ref = First(data, C, "chart")) {
      auto placement = Bounds(node);
      if (!placement || model.doc->slide_transforms.size() >= kMaxDocumentBlocks) return true;
      if (auto chart = ReadChart(model, content.links, ref, [&](Node* fill, size_t accent) {
        return fill ? content.colors.Resolve(fill, true) : content.colors.ThemeColor("accent" + std::to_string(accent + 1));
      })) {
        Block box;
        Place(model, content, node, *placement, parent, box);
        if (box.shape >= 0) {
          auto* pr = First(First(node, P, "nvGraphicFramePr"), P, "cNvPr");
          chart->description = base::UTF8ToUTF16(Attr(pr, "descr"));
          if (chart->description.empty()) chart->description = base::UTF8ToUTF16(Attr(pr, "name"));
          SlideGeometry item{SlideGeometry::Kind::kRectangle, box.bounds.size(), box.shape, {}, {}, 0};
          item.chart = std::move(chart);
          model.doc->slide_geometry[model.doc->sections.size() - 1].push_back(std::move(item));
        }
      }
      return true;
    }
    if (content.fixed_objects && !First(data, A, "tbl")) return true;
  }
  if (node->Is(P, "sp") || node->Is(P, "cxnSp") || node->Is(P, "pic")) {
    auto* nv = node->First(P, node->Is(P, "sp") ? "nvSpPr" : node->Is(P, "pic") ? "nvPicPr" : "nvCxnSpPr");
    auto* common = First(nv, P, "cNvPr");
    auto target = SlideLinkTarget(First(common, A, "hlinkClick"), content.links);
    if (!target.empty()) {
      if (auto rect = ShapePlacement(node, inherited)) {
        if (model.doc->slide_transforms.size() >= kMaxDocumentBlocks) return false;
        Block box;
        Place(model, content, node, *rect, parent, box);
        if (box.shape >= 0) {
          auto name = Attr(common, "descr");
          if (name.empty()) name = Attr(common, "name");
          model.doc->slide_actions[model.doc->sections.size() - 1].push_back(
              {box.shape, box.bounds.size(), std::move(target), base::UTF8ToUTF16(name),
               base::UTF8ToUTF16(Attr(First(common, A, "hlinkClick"), "tooltip"))});
        }
      }
    }
  }
  if (node->Is(P, "sp") || node->Is(P, "cxnSp")) {
    auto* props = node->First(P, "spPr");
    auto preset = Attr(First(props, A, "prstGeom"), "prst");
    if (preset.empty() && Placeholder(node) && First(props, A, "blipFill")) {
      auto found = inherited.placeholders.find(Key(Placeholder(node), false));
      if (found != inherited.placeholders.end())
        preset = Attr(First(First(found->second, P, "spPr"), A, "prstGeom"), "prst");
      if (preset.empty()) preset = "rect";
    }
    if (preset.empty() && node->Is(P, "cxnSp")) preset = "line";
    using Kind = SlideGeometry::Kind;
    auto match = PresetShape(preset);
    auto* custom = First(props, A, "custGeom");
    if (custom || match) {
      auto* style = node->First(P, "style");
      auto* reference = First(style, A, "fillRef");
      auto placeholder = content.colors.Resolve(reference, true);
      Node* picture = First(props, A, "blipFill");
      Node* solid = First(props, A, "solidFill");
      Node* gradient = First(props, A, "gradFill");
      Node* pattern_node = First(props, A, "pattFill");
      std::optional<uint32_t> fill;
      auto* theme = ThemeFill(reference, inherited);
      if (!solid && !gradient && !First(props, A, "noFill") && !pattern_node &&
          !First(props, A, "blipFill") && !First(props, A, "grpFill") && Attr(reference, "idx") != "0") {
        if (theme) {
          if (theme->Is(A, "blipFill")) picture = theme;
          if (theme->Is(A, "solidFill")) solid = theme;
          if (theme->Is(A, "gradFill")) gradient = theme;
          if (theme->Is(A, "pattFill")) pattern_node = theme;
        } else fill = placeholder;
      }
      const bool grouped = First(props, A, "grpFill") != nullptr;
      auto pattern_fill = grouped ? group.pattern : SlidePattern(pattern_node, content.colors, placeholder);
      if (grouped) fill = group.color;
      if (solid) fill = content.colors.Resolve(solid, true, placeholder);
      auto shading = ReadGradient(gradient, content.colors, placeholder,
                                  theme && theme != gradient && theme->Is(A, "gradFill") ? theme : nullptr);
      auto* line = First(props, A, "ln");
      auto* line_ref = First(style, A, "lnRef");
      Node* theme_line = nullptr;
      size_t line_index;
      if (base::StringToSizeT(Attr(line_ref, "idx"), &line_index) &&
          line_index && line_index <= inherited.line_styles.size())
        theme_line = inherited.line_styles[line_index - 1];
      auto line_color = Attr(line_ref, "idx") == "0" ? std::nullopt : content.colors.Resolve(line_ref, true);
      auto stroke = LineColor(line, content.colors, line_color,
                              LineColor(theme_line, content.colors, line_color, line_color));
      auto* stroke_fill = First(line, A, "gradFill");
      auto* theme_gradient = First(theme_line, A, "gradFill");
      const bool explicit_fill = stroke_fill || First(line, A, "solidFill") || First(line, A, "noFill") || First(line, A, "pattFill");
      auto stroke_gradient = ReadGradient(explicit_fill ? stroke_fill : theme_gradient, content.colors, line_color,
                                          stroke_fill ? theme_gradient : nullptr);
      if (!stroke_gradient.stops.empty()) stroke = SK_ColorWHITE;
      auto rect = ShapePlacement(node, inherited);
      SlidePictureFill image;
      if (picture && rect) {
        gfx::Size size(std::max(1, base::ClampRound(rect->size.width())), std::max(1, base::ClampRound(rect->size.height())));
        image = ReadSlidePictureFill(picture, *model.package, picture == theme ? inherited.theme_links : content.links,
                                     content.colors, placeholder, size);
      }
      auto custom_guides = custom && rect ? ReadGuides(custom, rect->size) : std::nullopt;
      auto paths = custom_guides ? ReadCustomPaths(custom, rect->size, *custom_guides) : std::vector<SlideGeometry::Path>{};
      auto* surface = First(props, A, "sp3d");
      auto* camera = First(First(props, A, "scene3d"), A, "camera");
      auto* rotation = First(camera, A, "rot");
      auto nonzero = [](Node* n, const char* key) { return Units(Attr(n, key), 1, 0, -INT_MAX, INT_MAX) != 0; };
      double contour_emu = 0;
      if (!base::StringToDouble(Attr(surface, "contourW"), &contour_emu) || !std::isfinite(contour_emu) ||
          (camera && camera->Attr("prst") != "orthographicFront") || nonzero(rotation, "lat") ||
          nonzero(rotation, "lon") || nonzero(rotation, "rev") || nonzero(surface, "extrusionH") ||
          First(surface, A, "bevelT") || First(surface, A, "bevelB")) contour_emu = 0;
      if (rect && (!custom || !paths.empty()) && (fill || image.picture || pattern_fill || stroke ||
          !shading.stops.empty() || (grouped && group.gradient) || contour_emu > 0)) {
        if (model.doc->slide_transforms.size() >= kMaxDocumentBlocks) return false;
        Block box;
        Place(model, content, node, *rect, parent, box);
        if (box.shape >= 0) {
          Kind kind = custom ? Kind::kRectangle : *match;
          auto& geometry = model.doc->slide_geometry[model.doc->sections.size() - 1];
          auto end = [&](const char* tag) {
            using End = SlideGeometry::LineEnd;
            End result;
            auto* node = First(line, A, tag);
            auto attribute = [&](const char* key) {
              const auto local = Attr(node, key);
              return local.empty() ? Attr(First(theme_line, A, tag), key) : local;
            };
            const auto type = attribute("type");
            if (type == "triangle") result.kind = End::kTriangle;
            else if (type == "stealth") result.kind = End::kStealth;
            else if (type == "diamond") result.kind = End::kDiamond;
            else if (type == "oval") result.kind = End::kOval;
            else if (type == "arrow") result.kind = End::kArrow;
            auto scale = [](const std::string& value) { return value == "sm" ? 2.f : value == "lg" ? 5.f : 3.f; };
            result.width = scale(attribute("w"));
            result.length = scale(attribute("len"));
            return result;
          };
          auto size = box.bounds.size();
          if (kind == Kind::kLine) {
            if (rect->zero_width) size.set_width(0);
            if (rect->zero_height) size.set_height(0);
          }
          SlideGeometry::DashPattern pattern;
          ReadLineDash(theme_line, pattern);
          ReadLineDash(line, pattern);
          auto width = Attr(line, "w");
          if (width.empty()) width = Attr(theme_line, "w");
          int64_t emu;
          const double pixels = base::StringToInt64(width, &emu) ? std::clamp(emu / 9525., .1, 512.) : 1.;
          geometry.push_back({kind, size, box.shape, fill, stroke, pixels, end("headEnd"), end("tailEnd"),
                              std::move(pattern), .5f, .5f, rect->size, std::move(shading)});
          geometry.back().stroke_gradient = std::move(stroke_gradient);
          geometry.back().bent_connector = preset == "bentConnector3";
          if ((geometry.back().bent_connector || custom_guides) && editable && !content.fixed_objects &&
              !model.package->signed_package && !model.doc->opening_viewport) {
            const bool connector = node->Is(P, "cxnSp");
            auto* nv = node->First(P, connector ? "nvCxnSpPr" : "nvSpPr");
            auto* locks = First(First(nv, P, connector ? "cNvCxnSpPr" : "cNvSpPr"), A, connector ? "cxnSpLocks" : "spLocks");
            if (!Flag(locks, "noAdjustHandles") && !Flag(locks, "noSelect") &&
                !First(First(nv, P, "cNvPr"), A, "hlinkClick") && GroupAllowsMovement(node->parent)) {
              if (custom_guides) geometry.back().handle = ReadSingleAxisHandle(custom, rect->size, *custom_guides);
              if (geometry.back().handle || geometry.back().bent_connector) {
                model.doc->connector_bends.try_emplace(box.shape);
                if (model.saving) model.bend_bindings.emplace(box.shape, Binding{path, custom ? custom : props->First(A, "prstGeom")});
              }
            }
          }
          if (kind == Kind::kLine && node->Is(P, "cxnSp") && !content.fixed_objects && rect->transform) {
            auto* connections = First(First(node, P, "nvCxnSpPr"), P, "cNvCxnSpPr");
            auto target = [&](const char* key, unsigned& site) {
              auto* endpoint = First(connections, A, key);
              return base::StringToUint(Attr(endpoint, "idx"), &site) ? Attr(endpoint, "id") : std::string();
            };
            unsigned start_site = 0, end_site = 0;
            auto start = target("stCxn", start_site), finish = target("endCxn", end_site);
            if (!start.empty() || !finish.empty()) {
              auto matrix = parent * rect->matrix;
              gfx::PointF last(rect->zero_width ? 0 : rect->size.width(), rect->zero_height ? 0 : rect->size.height());
              content.connectors.push_back({box.shape, start, finish, start_site, end_site, matrix.MapPoint(gfx::PointF()), matrix.MapPoint(last), parent});
              if (model.saving) model.move_bindings.emplace(box.shape, Model::SlidePlacementBinding{{path, props}, parent});
            }
          }
          if (surface && kind != Kind::kLine) {
            SlideGeometry::Surface face;
            auto length = [](Node* pr, const char* key, double fallback) {
              double emu;
              return base::StringToDouble(Attr(pr, key), &emu) && std::isfinite(emu) ?
                  std::clamp(emu / 9525., 0., 512.) : fallback;
            };
            const auto material = surface->Attr("prstMaterial");
            auto* lights = First(First(props, A, "scene3d"), A, "lightRig");
            const auto rig = Attr(lights, "rig");
            if (material == "flat" || material == "legacyFlat") face.diffuse = 0;
            else if (material == "metal" || material == "legacyMetal" || material == "dkEdge")
              face.specular = .85f;
            else if (material == "plastic" || material == "legacyPlastic" || material == "warmMatte")
              face.specular = material == "warmMatte" ? .1f : .45f;
            if (rig == "glow" || rig == "flat") face.contrast = .15f;
            else if (rig == "soft" || rig == "balanced" || rig == "twoPt") face.contrast = .6f;
            else if (rig == "harsh" || rig == "contrasting") face.contrast = 1.3f;
            if (auto* bevel = First(surface, A, "bevelT")) {
              face.bevel_width = length(bevel, "w", 8);
              face.bevel_height = length(bevel, "h", 8);
              face.soft_round = bevel->Attr("prst") == "softRound";
            }
            if (auto* bevel = First(surface, A, "bevelB")) {
              face.back_width = length(bevel, "w", 8);
              face.back_height = length(bevel, "h", 8);
            }
            const auto view = Attr(camera, "prst");
            const double depth = length(surface, "extrusionH", 0);
            if (view.find("Left") != view.npos) face.depth_x = depth * .5;
            if (view.find("Right") != view.npos) face.depth_x = -depth * .5;
            if (view.find("Top") != view.npos) face.depth_y = depth * .5;
            if (view.find("Bottom") != view.npos) face.depth_y = -depth * .5;
            face.side_color = content.colors.Resolve(First(surface, A, "extrusionClr"), true);
            const auto lighting = Attr(lights, "dir");
            if (!lighting.empty()) {
              face.light_x = lighting.find('l') != lighting.npos ? -1 : lighting.find('r') != lighting.npos ? 1 : 0;
              face.light_y = lighting.find('t') != lighting.npos ? -1 : lighting.find('b') != lighting.npos ? 1 : 0;
            }
            // Rectangular strips model a box bevel. Other paths retain their
            // own outline and receive frontal lighting only.
            if (custom || kind != Kind::kRectangle) {
              face.bevel_width = face.bevel_height = face.depth_x = face.depth_y = 0;
            }
            geometry.back().surface = face;
          }
          auto* nv = node->First(P, "nvSpPr");
          auto* locks = First(First(nv, P, "cNvSpPr"), A, "spLocks");
          if (node->Is(P, "sp") && kind != Kind::kLine && editable && !content.fixed_objects &&
              !model.package->signed_package && !model.doc->opening_viewport &&
              !Flag(locks, "noSelect") && !First(First(nv, P, "cNvPr"), A, "hlinkClick")) {
            if (!Flag(locks, "noMove") && GroupAllowsMovement(node->parent) && First(First(props, A, "xfrm"), A, "off") && parent.IsInvertible()) {
              model.doc->shape_offsets.try_emplace(box.shape);
              if (model.saving) model.move_bindings.emplace(box.shape, Model::SlidePlacementBinding{{path, props}, parent});
            }
            model.doc->shape_fills.try_emplace(box.shape);
            if (model.saving) model.fill_bindings.emplace(box.shape, Binding{path, props});
          }
          auto* effects = First(props, A, "effectLst");
          auto* effect_ref = First(style, A, "effectRef");
          size_t effect_index;
          if (!effects && base::StringToSizeT(Attr(effect_ref, "idx"), &effect_index) &&
              effect_index && effect_index <= inherited.effect_styles.size())
            effects = First(inherited.effect_styles[effect_index - 1], A, "effectLst");
          const auto effect_color = content.colors.Resolve(effect_ref, true);
          geometry.back().soft_edge = ReadSoftEdge(effects);
          geometry.back().shadow = ReadShadow(effects, "outerShdw", content.colors, effect_color);
          geometry.back().inner_shadow = ReadShadow(effects, "innerShdw", content.colors, effect_color);
          if (contour_emu > 0) {
            geometry.back().contour_width = std::min(512., contour_emu / 9525.);
            geometry.back().contour_color = content.colors.Resolve(First(surface, A, "contourClr"), true).value_or(0xff000000);
          }
          if (image.picture) geometry.back().picture_fill = std::make_shared<SlidePictureFill>(std::move(image));
          geometry.back().paths = std::move(paths);
          geometry.back().pattern_fill = std::move(pattern_fill);
          if (grouped && (group.gradient || group.pattern)) {
            auto& shape = geometry.back();
            gfx::Transform inverse;
            if ((parent * rect->matrix).GetInverse(&inverse)) {
              shape.group_gradient = group.gradient;
              shape.group_extent = group.extent;
              shape.group_to_local = inverse * group.to_slide;
            }
          }
          ApplyPresetAdjustments(First(props, A, "prstGeom"), geometry.back());
        }
      }
    }
  }
  if (node->Is(P, "pic")) {
    auto* fill = node->First(P, "blipFill");
    auto placement = ShapePlacement(node, inherited);
    if (!placement) return true;
    if (model.doc->slide_transforms.size() >= kMaxDocumentBlocks) return false;
    Block box;
    Place(model, content, node, *placement, parent, box);
    if (box.shape < 0) return true;
    auto* props = First(node->First(P, "nvPicPr"), P, "cNvPr");
    auto description = Attr(props, "descr");
    if (description.empty()) description = Attr(props, "name");
    auto paint = ReadSlidePictureFill(fill, *model.package, content.links, content.colors, {}, box.bounds.size());
    if (!paint.picture) return true;
    auto& image = *paint.picture;
    image.description = base::UTF8ToUTF16(description);
    const bool gif = model.package->Type(image.part) == "image/gif";
    auto* shape_properties = node->First(P, "spPr");
    auto* preset = First(shape_properties, A, "prstGeom");
    auto* custom = First(shape_properties, A, "custGeom");
    auto kind = PresetShape(Attr(preset, "prst"));
    std::shared_ptr<SlideGeometry> mask;
    if (custom || (kind && *kind != SlideGeometry::Kind::kRectangle)) {
      mask = std::make_shared<SlideGeometry>();
      mask->kind = kind.value_or(SlideGeometry::Kind::kRectangle);
      mask->local_size = placement->size;
      if (custom) {
        auto guides = ReadGuides(custom, placement->size);
        if (guides) mask->paths = ReadCustomPaths(custom, placement->size, *guides);
        if (mask->paths.empty()) mask.reset();
      } else ApplyPresetAdjustments(preset, *mask);
    }
    model.doc->slide_pictures[model.doc->sections.size() - 1].push_back({
        std::move(image), box.shape, gif, std::move(mask), box.bounds.size(), paint.picture_origin, paint.tile,
        ReadSoftEdge(First(shape_properties, A, "effectLst"))});
    return true;
  }
  if (node->Is(A, "tbl")) {
    Node* frame = node->parent;
    while (frame && !frame->Is(P, "graphicFrame")) frame = frame->parent;
    Node* xfrm = First(frame, P, "xfrm");
    auto rect = Coordinates(xfrm, "off", "ext");
    Node* grid = node->First(A, "tblGrid");
    if (rect && grid) {
      std::vector<double> x{0}, y{0};
      auto append_edge = [](std::vector<double>& edges, Node* item, std::string_view name) {
        int64_t length;
        if (!base::StringToInt64(item->Attr(name), &length) || length < 0) length = 0;
        edges.push_back(edges.back() + length);
      };
      for (Node* col : grid->All(A, "gridCol")) append_edge(x, col, "w");
      Node* table_properties = node->First(A, "tblPr");
      Node* definition = First(table_properties, A, "tableStyle");
      if (!definition) {
        const auto id = Value(First(table_properties, A, "tableStyleId"));
        const auto& styles = *inherited.table_styles;
        auto it = styles.definitions.find(id.empty() ? styles.default_id : base::ToUpperASCII(id));
        if (it != styles.definitions.end()) definition = it->second;
      }
      const bool rtl = Flag(table_properties, "rtl");
      const bool header = Flag(table_properties, "firstRow");
      const bool banded = Flag(table_properties, "bandRow");
      const bool footer = Flag(table_properties, "lastRow");
      const bool first_column = Flag(table_properties, "firstCol");
      const bool last_column = Flag(table_properties, "lastCol");
      const bool vertical_bands = Flag(table_properties, "bandCol");
      auto rows = node->All(A, "tr");
      for (Node* row : rows) append_edge(y, row, "h");
      if (x.back() > 0 && y.back() > 0) {
        const double sx = rect->width() / x.back(), sy = rect->height() / y.back();
        auto matrix = parent;
        matrix.Translate(rect->CenterPoint().x(), rect->CenterPoint().y());
        Orient(matrix, xfrm);
        matrix.Translate(-rect->width() / 2, -rect->height() / 2);
        for (size_t r = 0; r < rows.size(); ++r) {
          const bool header_row = header && r == 0;

          size_t c = 0;
          for (Node* cell : rows[r]->All(A, "tc")) {
            const size_t col = c++;
            if (col + 1 >= x.size() || Flag(cell, "hMerge") || Flag(cell, "vMerge")) continue;
            const size_t right = col + Units(cell->Attr("gridSpan"), 1, 1, 1, x.size() - 1 - col);
            const size_t bottom = r + Units(cell->Attr("rowSpan"), 1, 1, 1, rows.size() - r);
            const size_t columns = x.size() - 1;
            const bool footer_row = footer && bottom == rows.size();
            const bool first_col = first_column && col == 0, last = last_column && right == columns;
            std::vector<Node*> regions;
            std::vector<std::array<const char*, 6>> region_edges;
            auto add_region = [&](std::string_view name, size_t x1, size_t x2, size_t y1, size_t y2) {
              if (auto* region = First(definition, A, name)) {
                regions.push_back(region);
                region_edges.push_back({(rtl ? right == x2 : col == x1) ? "left" : "insideV",
                                        (rtl ? col == x1 : right == x2) ? "right" : "insideV",
                                        r == y1 ? "top" : "insideH", bottom == y2 ? "bottom" : "insideH",
                                        "tl2br", "tr2bl"});
              }
            };
            // DrawingML gives the top row and its corners precedence over the bottom row.
            add_region("wholeTbl", 0, columns, 0, rows.size());
            if (banded && !header_row && !footer_row)
              add_region((r - header) % 2 ? "band2H" : "band1H", 0, columns, r, bottom);
            if (vertical_bands && !first_col && !last)
              add_region((col - first_column) % 2 ? "band2V" : "band1V", col, right, 0, rows.size());
            if (last) add_region("lastCol", col, right, 0, rows.size());
            if (first_col) add_region("firstCol", col, right, 0, rows.size());
            if (footer_row) add_region("lastRow", 0, columns, r, bottom);
            if (footer_row && last) add_region(rtl ? "swCell" : "seCell", col, right, r, bottom);
            if (footer_row && first_col) add_region(rtl ? "seCell" : "swCell", col, right, r, bottom);
            if (header_row) add_region("firstRow", 0, columns, r, bottom);
            if (header_row && last) add_region(rtl ? "nwCell" : "neCell", col, right, r, bottom);
            if (header_row && first_col) add_region(rtl ? "neCell" : "nwCell", col, right, r, bottom);
            auto origin = matrix;
            origin.Translate((rtl ? x.back() - x[right] : x[col]) * sx, y[r] * sy);
            Placement area{gfx::SizeF((x[right] - x[col]) * sx, (y[bottom] - y[r]) * sy), {}};
            size_t first = model.doc->blocks.size();
            const auto previous = std::exchange(content.cell_style_parts, base::span<Node* const>(regions));
            if (!Paragraphs(model, cell, path, inherited, content, origin, editable, group)) return false;
            content.cell_style_parts = previous;
            auto* properties = cell->First(A, "tcPr");
            auto inset = [&](std::string_view key, double factor, int fallback) {
              int64_t emu;
              if (!base::StringToInt64(Attr(properties, key), &emu)) emu = fallback;
              return base::ClampRound(std::clamp(emu * factor, 0., 100000.));
            };
            auto margins = gfx::Insets::TLBR(inset("marT", sy, 45720), inset("marL", sx, 91440),
                                              inset("marB", sy, 45720), inset("marR", sx, 91440));
            const auto anchor = Attr(properties, "anchor");
            for (size_t i = first; i < model.doc->blocks.size(); ++i) {
              auto& block = model.doc->blocks[i];
              ApplyTextDirection(properties, block);
              block.slide_insets = margins;
              block.cell_alignment = anchor == "ctr" ? Block::CellAlignment::kCenter :
                  anchor == "b" ? Block::CellAlignment::kBottom : Block::CellAlignment::kTop;
              Place(model, content, cell, area, origin, block);
              block.slide_table_cell = true;
              if (i == first && block.shape >= 0) {
                auto& style = model.doc->slide_cells[block.shape];
                if (definition) {
                  for (auto& edge : style.edges) edge.color.reset();
                }
                auto fill = [&](Node* property, std::optional<uint32_t> placeholder = {}) {
                  if (!property) return;
                  if (property->Is(A, "noFill")) style.fill.reset();
                  else if (property->Is(A, "solidFill")) {
                    if (auto color = content.colors.Resolve(property, true, placeholder)) style.fill = color;
                  }
                };
                auto apply_fills = [&](Node* owner) {
                  if (owner) for (const auto& child : owner->children) fill(child.get());
                };
                auto line_style = [&](size_t side, Node* line, std::optional<uint32_t> placeholder = {}) {
                  if (!line) return;
                  auto& edge = style.edges[side];
                  if (auto* gradient = line->First(A, "gradFill")) {
                    auto paint = ReadGradient(gradient, content.colors, placeholder);
                    if (!paint.stops.empty()) {
                      edge.color = SK_ColorWHITE;
                      edge.gradient = std::make_shared<SlideGradient>(std::move(paint));
                    }
                  } else if (line->First(A, "solidFill") || line->First(A, "noFill")) {
                    edge.gradient = {};
                    edge.color = LineColor(line, content.colors, placeholder, edge.color);
                  }
                  int64_t width;
                  if (base::StringToInt64(Attr(line, "w"), &width))
                    edge.width = std::clamp(width * (side < 2 ? sx : side < 4 ? sy : std::sqrt(sx * sy)), 0., 512.);
                  ReadLineDash(line, edge.dash);
                };
                for (size_t layer = 0; layer < regions.size(); ++layer) {
                  auto* cell_style = First(regions[layer], A, "tcStyle");
                  auto* fill_ref = First(cell_style, A, "fillRef");
                  size_t idx;
                  if (base::StringToSizeT(Attr(fill_ref, "idx"), &idx)) {
                    Node* list = First(inherited.format_scheme, A, idx >= 1000 ? "bgFillStyleLst" : "fillStyleLst");
                    if (idx >= 1000) idx -= 1000;
                    if (!idx) style.fill.reset();
                    else if (list && idx <= list->children.size())
                      fill(list->children[idx - 1].get(), content.colors.Resolve(fill_ref, true));
                  }
                  apply_fills(First(cell_style, A, "fill"));
                  auto* borders = First(cell_style, A, "tcBdr");
                  const auto& sides = region_edges[layer];
                  for (size_t side = 0; side < sides.size(); ++side) {
                    Node* border = First(borders, A, sides[side]);
                    Node* ref = First(border, A, "lnRef");
                    if (base::StringToSizeT(Attr(ref, "idx"), &idx)) {
                      if (!idx) style.edges[side].color.reset();
                      else if (idx <= inherited.line_styles.size())
                        line_style(side, inherited.line_styles[idx - 1], content.colors.Resolve(ref, true));
                    }
                    line_style(side, First(border, A, "ln"));
                  }
                }
                apply_fills(properties);
                constexpr std::array direct = {"lnL", "lnR", "lnT", "lnB", "lnTlToBr", "lnBlToTr"};
                for (size_t side = 0; side < direct.size(); ++side)
                  line_style(side, First(properties, A, direct[side]));
              }
            }
          }
        }
        return true;
      }
    }
  }
  if (node->Is(A, "p")) {
    Block block;
    auto diagram = model.diagram_paragraphs.find(node);
    block.editable = editable || diagram != model.diagram_paragraphs.end();
    block.slide_fixed = content.fixed_objects;
    Binding binding{path, node, {}};
    Node* shape = date_owner ? date_owner : node->parent ? node->parent->parent.get() : nullptr;
    TextLanguage language;
    SlideParagraphStyle(inherited, content, node, shape, block, language);
    if (shape && shape->Is(P, "sp")) {
      auto* props = shape->First(P, "spPr");
      if (!First(props, A, "prstGeom") && !First(props, A, "custGeom")) {
        auto* effects = First(props, A, "effectLst");
        if (!block.mark.shadow) block.mark.shadow = ReadShadow(effects, "outerShdw", content.colors);
        if (!block.mark.inner_shadow) block.mark.inner_shadow = ReadShadow(effects, "innerShdw", content.colors);
      }
      if (auto rect = ShapePlacement(shape, inherited)) {
        Place(model, content, shape, *rect, parent, block);
        binding.slide_transform = rect->transform;
        block.fit_shape_to_text &= block.slide_direction == Block::TextDirection::kHorizontal && block.shape >= 0 && !block.slide_fixed &&
            rect->matrix.IsScaleOrTranslation() && rect->matrix.rc(0, 0) > 0 && rect->matrix.rc(1, 1) > 0;
      } else {
        block.fit_shape_to_text = false;
      }
    } else {
      block.fit_shape_to_text = false;
    }
    if (content.fixed_objects && block.shape < 0 && !(shape && shape->Is(A, "tc"))) return true;
    auto* text_body = date_owner ? date_owner : node->parent.get();
    if (content.text_body != text_body) {
      content.text_body = text_body;
      content.body_id = model.doc->blocks.size();
    }
    block.slide_body = content.body_id;
    if (auto it = model.doc->slide_actions.find(model.doc->sections.size() - 1);
        it != model.doc->slide_actions.end() && !it->second.empty() && it->second.back().shape == block.shape) {
      block.slide_shape_link = 0;
      if (!it->second.back().tooltip.empty()) block.link_tips[block.slide_shape_link] = it->second.back().tooltip;
      block.link_targets.push_back(it->second.back().target);
    }
    for (const auto& child : node->children) {
      const bool slide_number = child->Is(A, "fld") && base::EqualsCaseInsensitiveASCII(child->Attr("type"), "slidenum");
      Node* leaf = nullptr;
      if (child->Is(A, "br")) leaf = child.get();
      else if (child->Is(A, "r") || child->Is(A, "fld")) {
        leaf = child->First(A, "t");
        if (!leaf && (slide_number || (child->Is(A, "fld") &&
            base::ToLowerASCII(child->Attr("type")).starts_with("datetime")))) leaf = child.get();
        if (!leaf || child->Is(A, "fld")) block.editable = false;
      } else if (!child->name.empty() && child->name[0] != '#' && child->name[0] != '?' &&
                 !child->Is(A, "pPr") && !child->Is(A, "endParaRPr")) block.editable = false;
      if (!leaf) continue;
      auto* props = child->First(A, "rPr");
      Run run = block.mark;
      if (slide_number) run.text = base::NumberToString16(content.slide_number);
      else run.text = child->Is(A, "br") ? u"\n" : base::UTF8ToUTF16(leaf->Value());
      auto run_language = language;
      TextProperties(props, content.colors, run, run_language);
      if (auto date = SlideDate(child.get(), run_language.primary, content.field_time)) run.text = std::move(*date);
      if (run.shadow && !run.shadow->rotate && block.shape >= 0) {
        gfx::Transform inverse;
        if (model.doc->slide_transforms.at(block.shape).GetInverse(&inverse)) {
          const auto delta = inverse.MapPoint(gfx::PointF(run.shadow->x, run.shadow->y)) - inverse.MapPoint(gfx::PointF());
          run.shadow->x = delta.x();
          run.shadow->y = delta.y();
        }
      }
      if (auto target = SlideLinkTarget(First(props, A, "hlinkClick"), content.links); !target.empty()) {
        run.bookmark_link = static_cast<int>(block.link_targets.size());
        const auto tip = Attr(First(props, A, "hlinkClick"), "tooltip");
        if (!tip.empty()) block.link_tips[run.bookmark_link] = base::UTF8ToUTF16(tip);
        block.link_targets.push_back(std::move(target));
      }
      ResolveThemeFonts(inherited.fonts, run_language, run);
      binding.leaves.push_back(leaf);
      block.runs.push_back(std::move(run));
    }
    if (block.runs.empty()) TextProperties(node->First(A, "endParaRPr"), content.colors, block.mark, language);
    if (content.kinsoku && !block.relax_east_asian_breaks && (content.kinsoku_language.empty() ||
        language.primary.empty() || base::EqualsCaseInsensitiveASCII(content.kinsoku_language, language.primary) ||
        base::EqualsCaseInsensitiveASCII(content.kinsoku_language, language.alternate)))
      block.kinsoku = content.kinsoku;
    ResolveThemeFonts(inherited.fonts, language, block.mark);
    ResolveThemeFonts(inherited.fonts, language, block.list_marker);
    if (block.runs.empty()) block.runs.push_back(block.mark);
    if (diagram != model.diagram_paragraphs.end()) {
      block.fit_shape_to_text = false;
      if (model.saving) {
        binding = std::move(diagram->second.first);
        model.diagram_data_bindings.emplace(model.doc->blocks.size(), std::move(diagram->second.second));
      }
      model.diagram_paragraphs.erase(diagram);
    }
    return model.Add(std::move(block), std::move(binding));
  }
  const int first_member = model.doc->slide_transforms.size();
  const auto group_parent = parent;
  if (node->Is(P, "grpSp") || node->Is(P, "spTree")) {
    auto* props = node->First(P, "grpSpPr");
    auto* transform = First(props, A, "xfrm");
    if (node->Is(P, "grpSp")) {
      if (auto outer = Coordinates(transform, "off", "ext")) {
        int angle = 0;
        base::StringToInt(transform->Attr("rot"), &angle);
        content.rotation_origins.emplace(node, std::pair(parent.MapPoint(outer->CenterPoint()), angle / 60000.));
      }
    }
    parent = GroupTransform(transform, parent);
    if (auto* fill = First(props, A, "solidFill")) {
      group = {};
      group.color = content.colors.Resolve(fill, true);
    } else if (First(props, A, "gradFill") || First(props, A, "pattFill")) {
      group = {};
      group.pattern = SlidePattern(First(props, A, "pattFill"), content.colors);
      group.to_slide = parent;
      auto* xfrm = First(props, A, "xfrm");
      auto inner = Coordinates(xfrm, "chOff", "chExt"), outer = Coordinates(xfrm, "off", "ext");
      if (inner && outer) {
        if (auto* gradient = First(props, A, "gradFill")) {
          auto paint = ReadGradient(gradient, content.colors, {});
          if (!paint.stops.empty()) group.gradient = std::make_shared<SlideGradient>(std::move(paint));
        }
        group.extent = outer->size();
        group.to_slide.Translate(inner->x(), inner->y());
        group.to_slide.Scale(inner->width() / outer->width(), inner->height() / outer->height());
      }
    } else if (First(props, A, "noFill") || First(props, A, "blipFill")) {
      group = {};
    }
  }
  // Only descend the presentation and drawing vocabularies. In particular
  // inactive AlternateContent branches and vendor extension payloads stay opaque.
  if ((Namespace(node->uri) == P || Namespace(node->uri) == A) && node->Local() != "extLst")
    for (const auto& child : node->children) {
      if (date_paragraph && child->Is(P, "txBody")) continue;
      if (!Paragraphs(model, child.get(), path, inherited, content, parent, editable, group)) return false;
    }
  if (date_paragraph && !Paragraphs(model, date_paragraph, path, inherited, content, parent, false, group, node))
    return false;
  if (node->Is(P, "grpSp") && editable && !content.fixed_objects && !model.package->signed_package &&
      !model.doc->opening_viewport && GroupAllowsMovement(node) && group_parent.IsInvertible() && std::cmp_less(first_member, model.doc->slide_transforms.size())) {
    if (model.doc->slide_transforms.size() >= kMaxDocumentBlocks) return false;
    auto* props = First(node, P, "grpSpPr");
    auto* xfrm = First(props, A, "xfrm");
    auto inner = Coordinates(xfrm, "chOff", "chExt");
    if (inner && Coordinates(xfrm, "off", "ext")) {
      Placement placement{inner->size(), {}};
      placement.matrix.Translate(inner->x(), inner->y());
      Block frame;
      Place(model, content, node, placement, parent, frame);
      if (frame.shape >= 0) {
        model.doc->group_first_shape.emplace(frame.shape, first_member);
        for (int id = first_member; id < frame.shape; ++id)
          model.doc->shape_parent_group.try_emplace(id, frame.shape);
        auto& geometry = model.doc->slide_geometry[model.doc->sections.size() - 1];
        geometry.push_back({SlideGeometry::Kind::kRectangle, frame.bounds.size(), frame.shape, {}, {}, 0});
        geometry.back().group_frame = true;
        geometry.back().local_size = inner->size();
        model.doc->shape_offsets.try_emplace(frame.shape);
        if (model.saving) model.move_bindings.emplace(frame.shape, Model::SlidePlacementBinding{{path, props}, group_parent});
      }
    }
  }
  return true;
}

bool RelatedRoot(Package& package, const std::string& source, std::string_view role,
                 std::string_view element, std::string_view type, std::string& path, Node*& result) {
  Relationships links;
  if (!package.ReadLinks(source, links)) return false;
  auto* relation = Related(links, role);
  if (!relation) return true;
  path = relation->target;
  result = package.Part(path);
  return result && result->Is(P, element) && ContentType(package, path, type);
}
}  // namespace

std::shared_ptr<const OfficeDocument> Model::ReadWordDiagram(Node* ids, Node* theme_root, gfx::Size size) {
  auto* tree = DiagramTree(*this, links, ids, gfx::SizeF(size));
  if (!tree) return {};
  auto diagram = std::make_shared<OfficeDocument>();
  diagram->sections.emplace_back();
  diagram->paper_width = size.width();
  diagram->paper_height = size.height();
  Model reader(*package, *diagram);
  SlideContent content;
  content.links = links;
  content.fixed_objects = true;
  SlideLayout layout;
  auto* theme = First(theme_root, A, "themeElements");
  content.colors.scheme = First(theme, A, "clrScheme");
  layout.fonts = First(theme, A, "fontScheme");
  layout.format_scheme = First(theme, A, "fmtScheme");
  layout.object_defaults = First(theme_root, A, "objectDefaults");
  if (auto* lines = First(layout.format_scheme, A, "lnStyleLst")) layout.line_styles = lines->All(A, "ln");
  if (auto* effects = First(layout.format_scheme, A, "effectStyleLst")) layout.effect_styles = effects->All(A, "effectStyle");
  reader.diagram_nodes = diagram_nodes;
  const bool ok = ReadDiagramShapes(reader, tree, "http://schemas.openxmlformats.org/presentationml/2006/main",
                                    package->main, layout, content, {}, {});
  diagram_nodes = reader.diagram_nodes;
  if (!ok || (diagram->blocks.empty() && diagram->slide_geometry.empty())) return {};
  return diagram;
}

bool Model::WriteSlideAction(Node* root, const DocumentEdits::SlideAction& action) {
  using Kind = DocumentEdits::SlideAction::Kind;
  Node* list = root->First(P, "sldIdLst");
  if (!list || !doc->can_manage_slides) return false;
  auto slides = list->All(P, "sldId");
  if (action.slide >= slides.size()) return false;
  auto* source = slides[action.slide];
  if (action.kind == Kind::kMove) {
    if (action.destination >= slides.size()) return false;
    if (action.slide == action.destination) return true;
    auto* target = slides[action.destination];
    const bool after = action.slide < action.destination;
    // Sections refer to presentation slide IDs, independently of relationship IDs.
    // Move the section entry beside the same neighbour when section data exists.
    constexpr std::string_view section_ns = "http://schemas.microsoft.com/office/powerpoint/2010/main";
    if (auto* extensions = root->First(P, "extLst")) {
      for (auto* extension : extensions->All(P, "ext")) {
        for (const auto& sections : extension->children) {
          if (sections->uri != section_ns || sections->Local() != "sectionLst") continue;
          Node* member = nullptr;
          Node* neighbour = nullptr;
          const auto from_id = source->Attr("id"), to_id = target->Attr("id");
          for (const auto& section : sections->children) {
            for (const auto& ids : section->children) {
              if (ids->uri != section_ns || ids->Local() != "sldIdLst") continue;
              for (const auto& id : ids->children) {
                if (id->uri != section_ns || id->Local() != "sldId") continue;
                if (id->Attr("id") == from_id) member = id.get();
                if (id->Attr("id") == to_id) neighbour = id.get();
              }
            }
          }
          if (!member || !neighbour || member == neighbour) return false;
          auto item = member->parent->Take(member);
          neighbour->parent->Insert(std::move(item), after ? neighbour->Next() : neighbour);
        }
      }
    }
    auto item = list->Take(source);
    list->Insert(std::move(item), after ? target->Next() : target);
    modified.insert(package->main);
    return true;
  }
  auto rel = links.find(source->Attr("id", Ns::kOfficeRel));
  if (rel == links.end() || !rel->second.Is("slide")) return false;
  auto* part = package->Part(rel->second.target);
  if (!part || !part->Is(P, "sld")) return false;
  if (action.kind == Kind::kRename) {
    auto* common = part->First(P, "cSld");
    std::string name;
    if (!common || action.name.empty() ||
        !base::UTF16ToUTF8(action.name.data(), action.name.size(), &name) ||
        std::ranges::any_of(action.name, [](char16_t c) { return c < 32 || c == 0xfffe || c == 0xffff; }))
      return false;
    if (common->Attr("name") == name) return true;
    common->SetAttr("name", name);
  } else {
    const bool hide = action.kind == Kind::kHide;
    if (doc->hidden_slides.contains(action.slide) == hide) return true;
    part->SetAttr("show", hide ? "0" : "1");
  }
  modified.insert(rel->second.target);
  return true;
}

bool Model::Slides(Node* root) {
  doc->can_manage_slides = !package->signed_package && !doc->opening_viewport;
  const auto field_time = base::Time::Now();
  auto* size = root->First(P, "sldSz");
  doc->paper_width = Units(Attr(size, "cx"), 9525, doc->paper_width, 128, 3200);
  doc->paper_height = Units(Attr(size, "cy"), 9525, doc->paper_height, 128, 4800);
  if (const auto* rel = Related(links, "viewProps")) {
    auto* properties = package->Part(rel->target);
    auto* slide = First(First(properties, P, "slideViewPr"), P, "cSldViewPr");
    auto* common = First(slide, P, "cViewPr");
    auto& view = doc->slide_view;
    view.fit = Flag(common, "varScale");
    auto* scale = First(common, P, "scale");
    auto ratio = [&](const char* axis) {
      auto* fraction = First(scale, A, axis);
      int n, d;
      return base::StringToInt(Attr(fraction, "n"), &n) && n > 0 &&
             base::StringToInt(Attr(fraction, "d"), &d) && d > 0 ? double(n) / d : 0.;
    };
    const double sx = ratio("sx");
    if (sx > 0 && sx == ratio("sy")) view.scale = std::clamp(sx, .1, 4.);
    auto* origin = First(common, P, "origin");
    // PowerPoint stores the view origin and guide positions in eighths of a point.
    int x, y;
    if (base::StringToInt(Attr(origin, "x"), &x) && base::StringToInt(Attr(origin, "y"), &y))
      view.origin.emplace(std::clamp(base::ClampRound(x / 6.), -100000, 100000),
                          std::clamp(base::ClampRound(y / 6.), -100000, 100000));
    view.snap_grid = Attr(slide, "snapToGrid").empty() || Flag(slide, "snapToGrid");
    view.snap_objects = Flag(slide, "snapToObjects");
    if (auto* spacing = First(properties, P, "gridSpacing")) {
      int64_t cx, cy;
      if (base::StringToInt64(spacing->Attr("cx"), &cx) && cx > 0 &&
          base::StringToInt64(spacing->Attr("cy"), &cy) && cy > 0)
        view.grid = gfx::SizeF(cx / 9525., cy / 9525.);
    }
    if (auto* guides = First(slide, P, "guideLst"); guides && Flag(slide, "showGuides")) {
      for (auto* guide : guides->All(P, "guide")) {
        const auto orient = guide->Attr("orient");
        int position = Units(guide->Attr("pos"), 6, 0, -100000, 100000);
        if (orient.empty() || orient == "vert" || orient == "horz")
          view.visible_guides.push_back({orient == "horz", position});
      }
    }
  }
  Node* show = nullptr;
  if (const auto* rel = Related(links, "presProps")) {
    auto* properties = package->Part(rel->target);
    show = First(properties, P, "showPr");
    if (show) {
      doc->show_animations = show->Attr("showAnimation").empty() || Flag(show, "showAnimation");
      doc->use_slide_timings = show->Attr("useTimings").empty() || Flag(show, "useTimings");
      doc->loop_slides = Flag(show, "loop");
    }
  }
  auto* list = root->First(P, "sldIdLst");
  if (!list) return true;
  std::set<std::string> seen;
  TableStyles table_styles;
  if (auto* relation = Related(links, "tableStyles")) {
    Node* part = package->Part(relation->target);
    if (part && part->Is(A, "tblStyleLst")) {
      table_styles.default_id = base::ToUpperASCII(part->Attr("def"));
      for (Node* style : part->All(A, "tblStyle"))
        table_styles.definitions.try_emplace(base::ToUpperASCII(style->Attr("styleId")), style);
    }
  }
  auto* kinsoku = root->First(P, "kinsoku");
  std::shared_ptr<const std::pair<std::u16string, std::u16string>> custom_breaks;
  if (kinsoku)
    custom_breaks = std::make_shared<const std::pair<std::u16string, std::u16string>>(
        base::UTF8ToUTF16(kinsoku->Attr("invalStChars")), base::UTF8ToUTF16(kinsoku->Attr("invalEndChars")));
  int first_slide;
  if (!base::StringToInt(root->Attr("firstSlideNum"), &first_slide) || first_slide < 0 || first_slide > 9999)
    first_slide = 1;
  std::map<std::string, SlideLayout> layouts;
  const auto slides = list->All(P, "sldId");
  if (auto* shows = root->First(P, "custShowLst")) {
    std::map<std::string, size_t> sections;
    for (size_t i = 0; i < slides.size(); ++i) {
      auto rel = links.find(slides[i]->Attr("id", Ns::kOfficeRel));
      if (rel != links.end() && rel->second.Is("slide")) sections.emplace(rel->second.target, i);
    }
    for (auto* custom : shows->All(P, "custShow")) {
      auto* members = custom->First(P, "sldLst");
      if (!members) continue;
      auto& order = doc->custom_shows[custom->Attr("id")];
      for (auto* member : members->All(P, "sld")) {
        auto rel = links.find(member->Attr("id", Ns::kOfficeRel));
        if (rel == links.end() || !rel->second.Is("slide")) continue;
        auto it = sections.find(rel->second.target);
        if (it != sections.end()) order.push_back(it->second);
      }
    }
  }
  if (auto* range = First(show, P, "sldRg")) {
    auto& order = doc->slide_show_order.emplace();
    size_t first, last;
    if (base::StringToSizeT(range->Attr("st"), &first) && first > 0 &&
        base::StringToSizeT(range->Attr("end"), &last))
      for (size_t n = first - 1; n < std::min(last, slides.size()); ++n) order.push_back(n);
  } else if (auto* selected = First(show, P, "custShow")) {
    auto& order = doc->slide_show_order.emplace();
    auto it = doc->custom_shows.find(selected->Attr("id"));
    if (it != doc->custom_shows.end()) order = it->second;
  }
  auto& preview = doc->opening_viewport;
  if (preview && !preview->section) {
    for (size_t i = 0; i < slides.size(); ++i) {
      auto rel = links.find(slides[i]->Attr("id", Ns::kOfficeRel));
      if (rel == links.end() || !rel->second.Is("slide")) return false;
      auto* part = package->Part(rel->second.target);
      if (!part) return false;
      if (part->Attr("show").empty() || Flag(part, "show")) { preview->section = i; break; }
    }
    if (!preview->section && !slides.empty()) preview->section = 0;
  }
  if (preview && preview->section.value_or(SIZE_MAX) >= slides.size()) return false;
  for (auto* slide : slides) {
    auto it = links.find(slide->Attr("id", Ns::kOfficeRel));
    if (it == links.end() || !it->second.Is("slide")) return false;
    const auto& path = it->second.target;
    if (!seen.insert(path).second || !ContentType(*package, path, "presentationml.slide")) return false;
    const size_t section = doc->sections.size();
    doc->slide_by_part.emplace(path, section);
    doc->sections.push_back(base::NumberToString16(section + 1));
    if (preview && section != *preview->section) {
      doc->slide_backgrounds.emplace_back();
      continue;
    }
    Node* part = package->Part(path);
    if (!part || !part->Is(P, "sld")) return false;
    auto* common_slide = part->First(P, "cSld");
    const auto name = Attr(common_slide, "name");
    if (!name.empty()) doc->slide_names.emplace(section, base::UTF8ToUTF16(name));
    auto* tree = First(common_slide, P, "spTree");
    if (!tree) return false;
    Node* layout = nullptr;
    std::string layout_path;
    if (!RelatedRoot(*package, path, "slideLayout", "sldLayout", "presentationml.slidelayout",
                     layout_path, layout)) return false;
    auto [entry, added] = layouts.try_emplace(layout_path);
    if (added) {
      entry->second.default_links = &links;
      entry->second.defaults = root->First(P, "defaultTextStyle");
      entry->second.table_styles = &table_styles;
    }
    if (added && layout) {
      Rects master_bounds;
      Node* master = nullptr;
      std::string master_path;
      if (!RelatedRoot(*package, layout_path, "slideMaster", "sldMaster", "presentationml.slidemaster",
                       master_path, master)) return false;
      auto& style = entry->second;
      if (!package->ReadLinks(layout_path, style.layout_links)) return false;
      style.layout_override = layout->First(P, "clrMapOvr");
      if (master) {
        style.master_tree = First(master->First(P, "cSld"), P, "spTree");
        style.master_path = master_path;
        style.master_map = master->First(P, "clrMap");
        Placeholders(master, true, {}, master_bounds, style.master_placeholders);
        style.master_styles = master->First(P, "txStyles");
        if (!package->ReadLinks(master_path, style.master_links)) return false;
        if (auto* rel = Related(style.master_links, "theme")) {
          auto* theme_root = package->Part(rel->target);
          style.object_defaults = First(theme_root, A, "objectDefaults");
          auto* theme = First(theme_root, A, "themeElements");
          style.fonts = First(theme, A, "fontScheme");
          style.format_scheme = First(theme, A, "fmtScheme");
          if (First(First(style.format_scheme, A, "bgFillStyleLst"), A, "blipFill") ||
              First(First(style.format_scheme, A, "fillStyleLst"), A, "blipFill")) {
            if (!package->ReadLinks(rel->target, style.theme_links)) style.theme_links.clear();
          }
          if (auto* lines = First(style.format_scheme, A, "lnStyleLst"))
            style.line_styles = lines->All(A, "ln");
          if (auto* effects = First(style.format_scheme, A, "effectStyleLst"))
            style.effect_styles = effects->All(A, "effectStyle");
          style.color_scheme = First(theme, A, "clrScheme");
        }
      }
      auto* hf = layout->First(P, "hf");
      if (!hf) hf = First(master, P, "hf");
      style.date_placeholder_enabled = Attr(hf, "dt").empty() || Flag(hf, "dt");
      style.background = First(First(layout, P, "cSld"), P, "bg");
      if (!style.background) {
        style.background = First(First(master, P, "cSld"), P, "bg");
        style.background_from_master = true;
      }
      Placeholders(layout, false, master_bounds, style.bounds, style.placeholders);
    }
    if (!part->Attr("show").empty() && !Flag(part, "show")) doc->hidden_slides.insert(section);
    const size_t block_start = doc->blocks.size();
    SlideContent content;
    content.kinsoku_language = Attr(kinsoku, "lang");
    content.kinsoku = custom_breaks;
    content.field_time = field_time;
    content.slide_number = first_slide + static_cast<int64_t>(doc->sections.size()) - 1;
    const auto& style = entry->second;
    content.colors.scheme = style.color_scheme;
    content.colors.mapping = style.master_map;
    for (auto* override_map : {style.layout_override.get(), part->First(P, "clrMapOvr")}) {
      if (auto* map = First(override_map, A, "overrideClrMapping")) content.colors.mapping = map;
      else if (First(override_map, A, "masterClrMapping")) content.colors.mapping = style.master_map;
    }
    auto* background = First(First(part, P, "cSld"), P, "bg");
    if (!package->ReadLinks(path, content.links)) return false;
    if (const auto* rel = Related(content.links, "notesSlide")) {
      auto* notes = package->Part(rel->target);
      auto* shapes = First(First(notes, P, "cSld"), P, "spTree");
      std::u16string text;
      bool first = true;
      if (shapes) for (auto* shape : shapes->All(P, "sp")) {
        if (Attr(Placeholder(shape), "type") != "body") continue;
        auto* body = shape->First(P, "txBody");
        if (!body) continue;
        for (auto* paragraph : body->All(A, "p")) {
          if (!first) text += u'\n';
          first = false;
          for (const auto& run : paragraph->children) {
            if (run->Is(A, "br")) text += u'\n';
            else if (run->Is(A, "r") || run->Is(A, "fld"))
              text += base::UTF8ToUTF16(Value(run->First(A, "t")));
          }
        }
      }
      if (!AccountText(text.size())) return false;
      if (text.find_first_not_of(u" \t\r\n") != text.npos)
        doc->speaker_notes.emplace(section, std::move(text));
    }
    const auto& background_links = background ? content.links :
                                   style.background_from_master ? style.master_links : style.layout_links;
    doc->slide_backgrounds.push_back(ReadBackground(background ? background : style.background.get(), style, content.colors,
        *package, background_links, gfx::Size(doc->paper_width, doc->paper_height)));
    auto shows_parent = [](Node* root) {
      return root && (root->Attr("showMasterSp").empty() || Flag(root, "showMasterSp"));
    };
    auto draw_fixed = [&](Node* fixed_tree, const std::string& owner) {
      if (!fixed_tree) return true;
      SlideContent fixed;
      fixed.fixed_objects = true;
      fixed.kinsoku = content.kinsoku;
      fixed.kinsoku_language = content.kinsoku_language;
      fixed.slide_number = content.slide_number;
      fixed.field_time = field_time;
      fixed.colors = content.colors;
      return package->ReadLinks(owner, fixed.links) && Paragraphs(*this, fixed_tree, owner, style, fixed, {}, false);
    };
    if (shows_parent(part)) {
      if (shows_parent(layout) && !draw_fixed(style.master_tree, style.master_path)) return false;
      if (!draw_fixed(First(First(layout, P, "cSld"), P, "spTree"), layout_path)) return false;
    }
    if (!Paragraphs(*this, tree, path, style, content)) return false;
    for (const auto& [id, target] : content.site_geometry) {
      if (!First(First(target.shape->First(P, "txBody"), A, "bodyPr"), A, "spAutoFit")) continue;
      const auto& matrix = doc->slide_transforms.at(id);
      auto shift = [&](float x, float y) {
        auto parent = target.parent.MapVector(gfx::Vector3dF(x * target.placement.size.width() / target.size.width(),
                                                            y * target.placement.size.height() / target.size.height(), 0));
        auto rotated = matrix.MapVector(gfx::Vector3dF(x, y, 0));
        return gfx::Vector2dF(parent.x()-rotated.x(), parent.y()-rotated.y());
      };
      doc->slide_resize_bases.emplace(id, OfficeDocument::ResizeBasis{shift(.5f, 0), shift(0, .5f)});
    }
    if (!content.connectors.empty()) {
      std::map<std::string, int> ids;
      for (const auto& [owner, shape] : content.shapes) {
        for (const auto& child : owner->children) {
          if (auto* properties = First(child.get(), P, "cNvPr")) {
            ids.emplace(properties->Attr("id"), shape);
            break;
          }
        }
      }
      for (const auto& connector : content.connectors) {
        auto target = [&](const std::string& id) {
          auto it = ids.find(id);
          return id.empty() || it == ids.end() ? connector.shape : it->second;
        };
        int start = target(connector.start), end = target(connector.end);
        for (int id : {start, end}) {
          auto geometry = content.site_geometry.find(id);
          if (geometry != content.site_geometry.end() && !doc->slide_sites.contains(id))
            if (auto resolve = SlideSites(geometry->second)) doc->slide_sites.emplace(id, std::move(resolve));
        }
        if (start != connector.shape || end != connector.shape)
          doc->slide_connections.emplace(connector.shape, OfficeDocument::SlideConnection{start, end, connector.first, connector.last, connector.start_site, connector.end_site, connector.parent});
      }
    }
    auto* transition = part->First(P, "transition");
    if (!transition) {
      for (const auto& child : part->children) {
        if (IsAlternate(*child)) transition = First(SelectBranch(*child), P, "transition");
        if (transition) break;
      }
    }
    unsigned advance;
    if (!Attr(transition, "advClick").empty() && !Flag(transition, "advClick"))
      doc->slides_without_click_advance.insert(section);
    if (base::StringToUint(Attr(transition, "advTm"), &advance))
      doc->slide_advance_ms.emplace(section, advance);
    auto* visual = First(transition, P, "fade");
    if (!visual) visual = First(transition, P, "push");
    if (!visual) visual = First(transition, P, "wipe");
    if (!visual) visual = First(transition, P, "split");
    if (!visual) {
      auto* cut = First(transition, P, "cut");
      if (cut && Flag(cut, "thruBlk")) visual = cut;
    }
    if (visual) {
      auto speed = transition->Attr("spd");
      int duration = speed == "slow" ? 1000 : speed == "med" ? 750 : 500;
      for (const auto& attr : transition->attrs) {
        if (attr.uri != "http://schemas.microsoft.com/office/powerpoint/2010/main" || !attr.name.ends_with(":dur")) continue;
        int ms;
        if (base::StringToInt(attr.value, &ms) && ms >= 0) duration = ms;
      }
      if (duration) {
        auto& effect = doc->slide_transitions[section];
        effect.duration_ms = duration;
        if (visual->Is(P, "cut")) effect.kind = OfficeDocument::SlideTransition::kCut;
        effect.through_black = visual->Is(P, "fade") && Flag(visual, "thruBlk");
        if (visual->Is(P, "split")) {
          effect.kind = OfficeDocument::SlideTransition::kSplit;
          effect.split_vertical = visual->Attr("orient") == "vert";
          effect.split_out = visual->Attr("dir") != "in";
        }
        if (visual->Is(P, "push")) effect.kind = OfficeDocument::SlideTransition::kPush;
        if (visual->Is(P, "wipe")) effect.kind = OfficeDocument::SlideTransition::kWipe;
        const auto dir = visual->Attr("dir");
        if (dir == "r") effect.direction = {1, 0};
        else if (dir == "u") effect.direction = {0, -1};
        else if (dir == "d") effect.direction = {0, 1};
      }
    }
    if (auto* timing = part->First(P, "timing")) {
      OfficeDocument::SlideBuild build;
      ReadSlideBuild(timing, content, {doc->paper_width, doc->paper_height}, build,
                     base::span(doc->blocks).subspan(block_start), block_start);
      if (!build.animations.empty()) doc->slide_builds.emplace(section, std::move(build));
    }
  }
  doc->NumberSlideParagraphs();
  return true;
}

bool Model::WriteShapeOffset(int shape, gfx::Vector2d delta) {
  auto binding = move_bindings.find(shape);
  gfx::Transform inverse;
  if (!doc->shape_offsets.contains(shape) || binding == move_bindings.end() || !binding->second.parent.GetInverse(&inverse)) return false;
  auto local = inverse.MapVector(gfx::Vector3dF(delta.x(), delta.y(), 0));
  auto* off = First(First(binding->second.properties.container, A, "xfrm"), A, "off");
  int64_t x, y;
  if (!base::StringToInt64(Attr(off, "x"), &x) || !base::StringToInt64(Attr(off, "y"), &y)) return false;
  if (!SetSlideCoordinate(off, "x", local.x(), x) || !SetSlideCoordinate(off, "y", local.y(), y)) return false;
  modified.insert(binding->second.properties.part);
  return true;
}

bool Model::WriteSlideConnections(const std::map<int, gfx::Vector2d>& offsets) {
  for (const auto& [id, connection] : doc->slide_connections) {
    const auto parent_delta = doc->SlideOffset(id, offsets);
    auto a = doc->SlideOffset(connection.start_shape, offsets) - parent_delta;
    auto b = doc->SlideOffset(connection.end_shape, offsets) - parent_delta;
    auto start = doc->SlideEndpoint(connection, true), end = doc->SlideEndpoint(connection, false);
    if (a.IsZero() && b.IsZero() && start == connection.start && end == connection.end) continue;
    auto binding = move_bindings.find(id);
    gfx::Transform inverse;
    if (binding == move_bindings.end() || !binding->second.parent.GetInverse(&inverse)) return false;
    auto local = [&](gfx::PointF point, gfx::Vector2d delta) {
      point.Offset(delta.x(), delta.y());
      return inverse.MapPoint(point);
    };
    auto first = local(start, a), last = local(end, b);
    auto* transform = First(binding->second.properties.container, A, "xfrm");
    auto* off = First(transform, A, "off");
    auto* ext = First(transform, A, "ext");
    if (!off || !ext) return false;
    if (!SetSlideCoordinate(off, "x", std::min(first.x(), last.x())) ||
        !SetSlideCoordinate(off, "y", std::min(first.y(), last.y())) ||
        !SetSlideCoordinate(ext, "cx", std::abs(last.x() - first.x())) ||
        !SetSlideCoordinate(ext, "cy", std::abs(last.y() - first.y()))) return false;
    transform->SetAttr("rot", "0");
    transform->SetAttr("flipH", first.x() > last.x() ? "1" : "0");
    transform->SetAttr("flipV", first.y() > last.y() ? "1" : "0");
    modified.insert(binding->second.properties.part);
  }
  return true;
}

bool Model::WriteConnectorBend(int shape, int adjustment) {
  auto it = bend_bindings.find(shape);
  if (it == bend_bindings.end()) return false;
  auto* preset = it->second.container.get();
  auto* guides = preset->First(A, "avLst");
  if (!guides) guides = preset->Add("avLst");
  std::string name = "adj1";
  if (preset->Is(A, "custGeom")) {
    auto* handle = First(First(preset, A, "ahLst"), A, "ahXY");
    name = Attr(handle, "gdRefX");
    if (name.empty()) name = Attr(handle, "gdRefY");
  }
  Node* bend = nullptr;
  for (auto* guide : guides->All(A, "gd")) if (guide->Attr("name") == name) bend = guide;
  if (!bend) {
    if (preset->Is(A, "custGeom")) return false;
    bend = guides->Add("gd");
    bend->SetAttr("name", "adj1");
  }
  bend->SetAttr("fmla", "val " + base::NumberToString(adjustment));
  modified.insert(it->second.part);
  return true;
}

bool Model::WriteShapeFill(int shape, uint32_t rgb) {
  const auto found = fill_bindings.find(shape);
  if (found == fill_bindings.end() || rgb > 0xffffff) return false;
  auto* props = found->second.container.get();
  auto* geometry = props->First(A, "prstGeom");
  if (!geometry) return false;
  for (auto name : {"noFill", "solidFill", "gradFill", "blipFill", "pattFill", "grpFill"})
    if (auto* prior = props->First(A, name)) props->Take(prior);
  // spPr is in the Presentation namespace. Reuse the geometry's DrawingML
  // prefix and any local namespace declarations for the new fill element.
  auto copy = geometry->Clone(false);
  copy->name.replace(copy->name.size() - geometry->Local().size(), geometry->Local().size(), "solidFill");
  std::erase_if(copy->attrs, [](const Attribute& a) { return a.uri != "http://www.w3.org/2000/xmlns/"; });
  copy->text.clear();
  props->Insert(std::move(copy), geometry->Next())->Add("srgbClr")->SetAttr("val", base::StringPrintf("%06X", rgb));
  modified.insert(found->second.part);
  return true;
}

bool Model::ResizeSlideShape(Binding& binding, const Block& block, gfx::Size size) {
  if (!block.fit_shape_to_text || size.IsEmpty() || size.width() > 100000 || size.height() > 100000 ||
      !binding.slide_transform || block.bounds.IsEmpty()) return false;
  auto* body = binding.container->parent.get();
  Node* props = First(body->parent.get(), P, "spPr");
  if (!props) return false;
  Node* xfrm = props->First(A, "xfrm");
  if (!xfrm) {
    // Store a local override, keeping the master and other slides untouched.
    // Declare DrawingML here since its prefix can differ between parts.
    auto local = std::make_unique<Node>();
    local->uri = binding.slide_transform->uri;
    local->name = "crOfficeDrawing:xfrm";
    local->SetAttr("xmlns:crOfficeDrawing", local->uri, "http://www.w3.org/2000/xmlns/");
    xfrm = props->Insert(std::move(local), props->children.empty() ? nullptr : props->children.front().get());
  }
  // An incomplete placeholder transform may already have local properties.
  // Materialize the same geometry selected by ShapePlacement when reading.
  if (xfrm != binding.slide_transform) {
    for (auto tag : {"off", "ext"}) {
      Node* source = binding.slide_transform->First(A, tag);
      if (!source) return false;
      Node* child = xfrm->First(A, tag);
      if (!child) child = xfrm->Add(tag, std::string_view(tag) == "off" ? xfrm->First(A, "ext") : nullptr);
      const bool offset = std::string_view(tag) == "off";
      for (auto key : {offset ? "x" : "cx", offset ? "y" : "cy"}) child->SetAttr(key, source->Attr(key));
    }
  }
  Node* extent = xfrm->First(A, "ext");
  if (!extent) return false;
  auto resize = [&](const char* name, int before, int after) {
    if (before == after) return true;
    int64_t emu;
    if (!base::StringToInt64(extent->Attr(name), &emu) || emu <= 0) return false;
    extent->SetAttr(name, base::NumberToString(base::ClampRound<int64_t>(static_cast<double>(emu) * after / before)));
    return true;
  };
  doc->fitted_slide_sizes[block.shape] = size;
  return resize("cx", block.bounds.width(), size.width()) && resize("cy", block.bounds.height(), size.height());
}

namespace {
// Only emit direct overrides for properties changed by the toolbar. Inherited
// theme fonts and the other properties on the original run stay in the package.
void WriteSlideTextStyle(Node* owner, const Run& run, const Run& original) {
  Node* props = owner->First(A, "rPr");
  auto properties = [&] {
    if (!props) props = owner->Add("rPr", owner->children.empty() ? nullptr : owner->children.front().get());
    return props;
  };
  if (run.rgb && run.rgb != original.rgb) {
    Node* target = properties();
    for (auto name : {"noFill", "solidFill", "gradFill", "blipFill", "pattFill", "grpFill"})
      if (auto* fill = target->First(A, name)) target->Take(fill);
    Node* before = nullptr;
    for (const auto& child : target->children) {
      if (!child->Is(A, "ln")) { before = child.get(); break; }
    }
    target->Add("solidFill", before)->Add("srgbClr")->SetAttr("val", base::StringPrintf("%06X", *run.rgb));
  }
  if (run.highlight != original.highlight) {
    Node* target = properties();
    if (auto* prior = target->First(A, "highlight")) target->Take(prior);
    Node* before = nullptr;
    for (const auto& child : target->children) {
      constexpr std::string_view following = " uLnTx uLn uFillTx uFill latin ea cs sym hlinkClick hlinkMouseOver rtl extLst ";
      if (following.find(" " + std::string(child->Local()) + " ") != std::string_view::npos) {
        before = child.get();
        break;
      }
    }
    auto* color = target->Add("highlight", before)->Add("srgbClr");
    color->SetAttr("val", base::StringPrintf("%06X", run.highlight.value_or(0)));
    // An explicit transparent highlight also clears a highlight inherited from the layout.
    if (!run.highlight) color->Add("alpha")->SetAttr("val", "0");
  }
  if (run.bold != original.bold) properties()->SetAttr("b", run.bold ? "1" : "0");
  if (run.italic != original.italic) properties()->SetAttr("i", run.italic ? "1" : "0");
  if (run.underline != original.underline || run.slide_underline != original.slide_underline) {
    switch (run.underline) {
      case Run::Underline::kNone: properties()->SetAttr("u", "none"); break;
      case Run::Underline::kSingle: properties()->SetAttr("u", "sng"); break;
      case Run::Underline::kDouble: properties()->SetAttr("u", "dbl"); break;
      case Run::Underline::kWords: properties()->SetAttr("u", "words"); break;
    }
  }
  if (run.strike != original.strike || run.double_strike != original.double_strike)
    properties()->SetAttr("strike", run.strike ? "sngStrike" : "noStrike");
  if (run.half_points && run.half_points != original.half_points)
    properties()->SetAttr("sz", base::NumberToString(run.half_points * 50));
  auto font = [&](const char* tag, const std::string& family, const std::string& inherited,
                  std::string_view following) {
    if (family == inherited) return;
    Node* parent = properties();
    Node* child = parent->First(A, tag);
    if (!child) {
      Node* before = nullptr;
      for (const auto& next : parent->children) {
        if (following.find(" " + std::string(next->Local()) + " ") != std::string_view::npos) {
          before = next.get();
          break;
        }
      }
      child = parent->Add(tag, before);
    }
    child->SetAttr("typeface", family);
  };
  font("latin", run.family, original.family, " ea cs sym hlinkClick hlinkMouseOver rtl extLst ");
  font("ea", run.east_asian_family, original.east_asian_family, " cs sym hlinkClick hlinkMouseOver rtl extLst ");
  font("cs", run.complex_family, original.complex_family, " sym hlinkClick hlinkMouseOver rtl extLst ");
}
}  // namespace

void Model::UpdateSlide(Binding& binding, const Block& block, const BlockEdit& edit) {
  const auto& runs = edit.runs;
  Node* paragraph = binding.container;
  if (binding.leaves.empty()) {
    auto* run = paragraph->Add("r", paragraph->First(A, "endParaRPr"));
    if (auto* mark = paragraph->First(A, "endParaRPr")) {
      auto properties = mark->Clone();
      properties->name.replace(properties->name.size() - std::string_view("endParaRPr").size(),
                               std::string_view("endParaRPr").size(), "rPr");
      run->Insert(std::move(properties));
    }
    binding.leaves.push_back(run->Add("t"));
  }
  std::set<Node*> boundaries;
  size_t cursor = 0;
  for (size_t origin = 0; origin < binding.leaves.size(); ++origin) {
    const size_t first = cursor;
    while (cursor < runs.size() && runs[cursor].origin == origin) ++cursor;
    if (cursor == first + 1 && !runs[first].split_style &&
        runs[first] == block.original[origin]) continue;
    Node* leaf = binding.leaves[origin];
    const bool was_break = leaf->Is(A, "br");
    Node* owner = was_break ? leaf : leaf->parent.get();
    Node* props = owner->First(A, "rPr");
    auto insert = [&](bool line_break) {
      auto copy = owner->Clone(false);
      const std::string_view tag = line_break ? "br" : "r";
      copy->name.replace(copy->name.size() - owner->Local().size(), owner->Local().size(), tag);
      if (was_break != line_break)
        std::erase_if(copy->attrs, [](const Attribute& attr) {
          return attr.uri != "http://www.w3.org/2000/xmlns/";
        });
      Node* node = paragraph->Insert(std::move(copy), owner);
      if (props) node->Insert(props->Clone());
      return node;
    };
    bool retained = false;
    for (size_t j = first; j < cursor; ++j) {
      if (runs[j].split_style) {
        boundaries.insert(paragraph->Add("br", owner));
        continue;
      }
      std::u16string_view text = runs[j].text;
      for (;;) {
        size_t newline = text.find(u'\n');
        auto part = text.substr(0, newline);
        if (!part.empty()) {
          Node* target;
          if (!retained && !was_break) {
            // Keep extensions and namespace declarations on the original run.
            Node* copied = paragraph->Insert(owner->Clone(), owner);
            target = copied->First(A, "t");
            retained = true;
          } else {
            target = insert(false)->Add("t");
          }
          WriteSlideTextStyle(target->parent.get(), runs[j], block.original[origin]);
          target->SetText(base::UTF16ToUTF8(part));
        }
        if (newline == text.npos) break;
        WriteSlideTextStyle(insert(true), runs[j], block.original[origin]);
        text.remove_prefix(newline + 1);
      }
    }
    paragraph->Take(owner);
  }
  auto apply_alignment = [&](Node* target, size_t index) {
    if (index >= edit.paragraphs.size()) return;
    const auto& alignment = edit.paragraphs[index].alignment;
    if (alignment.empty()) return;
    Node* ppr = target->First(A, "pPr");
    if (!ppr) ppr = target->Add("pPr", target->children.empty() ? nullptr : target->children.front().get());
    ppr->SetAttr("algn", alignment == "center" ? "ctr" : alignment == "right" ? "r" :
                          alignment == "both" ? "just" : "l");
  };
  if (boundaries.empty()) { apply_alignment(paragraph, 0); return; }
  size_t split_index = 0;
  Node* before = paragraph->Next();
  Node* ppr = paragraph->First(A, "pPr");
  Node* end = paragraph->First(A, "endParaRPr");
  Node* current = paragraph;
  auto children = std::exchange(paragraph->children, {});
  for (auto& child : children) {
    if (!boundaries.contains(child.get())) {
      current->Insert(std::move(child));
      continue;
    }
    if (end) current->Insert(end->Clone());
    auto next = paragraph->Clone(false);
    std::erase_if(next->attrs, [](const Attribute& attr) {
      return attr.uri != "http://www.w3.org/2000/xmlns/";
    });
    current = paragraph->parent->Insert(std::move(next), before);
    ++split_index;
    if (ppr) {
      auto* properties = current->Insert(ppr->Clone());
      if (auto* number = properties->First(A, "buAutoNum"))
        std::erase_if(number->attrs, [](const Attribute& a) { return a.uri.empty() && a.name == "startAt"; });
    }
    apply_alignment(current, split_index);
  }
  apply_alignment(paragraph, 0);
}
}  // namespace croffice::ooxml
