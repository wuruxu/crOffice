#include "crOffice/engine/model.h"
#include "crOffice/engine/word_fonts.h"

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
#include "base/i18n/break_iterator.h"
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

Node* ShapeLocks(Node* shape) {
  return First(First(First(shape, P, "nvSpPr"), P, "cNvSpPr"), A, "spLocks");
}

// Work in slide pixels, retaining fractional EMUs until the view is placed.
struct Placement {
  gfx::SizeF size;
  gfx::Transform matrix;
  bool zero_width = false, zero_height = false;
  raw_ptr<Node> transform = nullptr;
};

std::optional<Placement> Bounds(Node* shape) {
  auto* transform = shape->Is(P, "graphicFrame") ? First(shape, P, "xfrm") : First(First(shape, P, "spPr"), A, "xfrm");
  const auto preset = Attr(First(First(shape, P, "spPr"), A, "prstGeom"), "prst");
  const bool line = shape->Is(P, "cxnSp") || preset == "line" || PresetShape(preset) == SlideGeometry::Kind::kLine;
  auto rect = Coordinates(transform, "off", "ext", line);
  if (!rect) return {};
  gfx::Transform matrix;
  matrix.Translate(rect->CenterPoint().x(), rect->CenterPoint().y());
  Orient(matrix, transform);
  matrix.Translate(-rect->width() / 2, -rect->height() / 2);
  return Placement{gfx::SizeF(rect->width() > 0 ? rect->width() : 1.f, rect->height() > 0 ? rect->height() : 1.f), matrix, rect->width() == 0, rect->height() == 0, transform};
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
  bool footer_placeholder_enabled = true, number_placeholder_enabled = true;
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
    } else if ((source = color_node("hslClr")) || (source = color_node("scrgbClr"))) {
      auto value = DrawingComponentColor(source);
      if (!value) return {};
      color = *value;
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
  auto flip = Attr(gradient, "flip");
  if (flip.empty()) flip = Attr(inherited, "flip");
  result.tile_flip_x = flip == "x" || flip == "xy";
  result.tile_flip_y = flip == "y" || flip == "xy";
  auto* tile = First(gradient, A, "tileRect");
  if (!tile) tile = First(inherited, A, "tileRect");
  if (tile) {
    auto edge = [&](const char* side) { return DrawingPercent(tile->Attr(side), 0, -100, 100); };
    const double l = edge("l"), t = edge("t"), w = 1 - l - edge("r"), h = 1 - t - edge("b");
    if (w > 0 && h > 0) result.tile = gfx::RectF(l, t, w, h);
  }
  auto rotation = Attr(gradient, "rotWithShape");
  if (rotation.empty()) rotation = Attr(inherited, "rotWithShape");
  result.rotate_with_shape = rotation != "0" && rotation != "false";
  return result;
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
    ReadPictureEffects(*result.picture, blip, [&](Node* node) { return colors.Resolve(node, true, placeholder); });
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
  ReadPictureEffects(*result.picture, blip, [&](Node* node) { return colors.Resolve(node, true, placeholder); });
  result.picture_origin = visible.origin();
  return result;
}

std::optional<WordShading> SlidePattern(Node* node, const SlideColors& colors, std::optional<uint32_t> placeholder = {});

SlideBackground ReadBackground(Node* bg, const SlideLayout& style, const SlideColors& colors,
                               const Package& package, const Relationships& owner_links, gfx::Size size) {
  auto* owner = First(bg, P, "bgPr");
  Node* pattern = First(owner, A, "pattFill");
  Node* solid = First(owner, A, "solidFill");
  Node* gradient = First(owner, A, "gradFill");
  Node* picture = First(owner, A, "blipFill");
  const Relationships* links = &owner_links;
  auto* reference = First(bg, P, "bgRef");
  auto placeholder = colors.Resolve(reference, true);
  if (auto* fill = ThemeFill(reference, style)) {
    pattern = fill->Is(A, "pattFill") ? fill : nullptr;
    solid = fill->Is(A, "solidFill") ? fill : nullptr;
    gradient = fill->Is(A, "gradFill") ? fill : nullptr;
    picture = fill->Is(A, "blipFill") ? fill : nullptr;
    links = &style.theme_links;
  }
  uint32_t base_color = SK_ColorBLACK | colors.DefaultColor("bg1", 0xffffff);
  if (!solid && !gradient && placeholder) base_color = *placeholder;
  SlideBackground result{colors.Resolve(solid, true, placeholder).value_or(base_color), ReadGradient(gradient, colors, placeholder)};
  result.pattern = SlidePattern(pattern, colors, placeholder);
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
  if (!Attr(props, "kumimoji").empty()) run.kumimoji = Flag(props, "kumimoji");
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
  std::map<std::string, Node*> diagram_frames;
  struct DiagramMember { std::string drawing, semantic; int order = -1, level = -1, branch = -1; };
  std::map<std::string, std::map<int, DiagramMember>> diagrams;
  std::map<int, std::shared_ptr<const OfficeChart>> charts;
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
  const auto axis = base::ToLowerASCII(Value(First(First(behavior, P, "attrNameLst"), P, "attrName")));
  if (axis != "ppt_x" && axis != "ppt_y") return;
  const auto mode = animation->Attr("calcmode");
  if (!mode.empty() && mode != "lin" && mode != "discrete") return;
  auto* list = animation->First(P, "tavLst");
  int duration;
  if (!base::StringToInt(Attr(First(behavior, P, "cTn"), "dur"), &duration) || duration <= 0) return;
  auto track = std::make_shared<OfficeDocument::SlideEffect::Track>();
  const std::string position = "#" + axis;
  const std::string half = axis == "ppt_x" ? "#ppt_w/2" : "#ppt_h/2";
  using Position = OfficeDocument::SlideEffect::Position;
  auto parse = [&](std::string_view value, int ms) -> std::optional<Position> {
    Position point{ms};
    point.discrete = mode == "discrete";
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
      if (!base::StringToInt(key->Attr("tm"), &time) ||
          time < 0 || time > 100000) return;
      const int ms = base::ClampRound(duration * (time / 100000.0));
      if (!track->empty() && ms <= track->back().ms) return;
      auto* val = key->First(P, "val");
      auto value = Attr(First(val, P, "strVal"), "val");
      if (value.empty()) value = Attr(First(val, P, "fltVal"), "val");
      auto point = parse(value, ms);
      if (!point) return;
      if (auto formula = key->Attr("fmla"); !formula.empty()) {
        point->formula = OfficeDocument::SlideEffect::PositionFormula::Parse(formula);
        if (!point->formula) return;
      }
      track->push_back(std::move(*point));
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
  if (!track->empty() && mode == "discrete" && track->back().ms < duration) {
    auto end = track->back();
    end.ms = duration;
    track->push_back(end);
  }
  if (track->size() < 2 || track->front().ms != 0 || track->back().ms != duration) return;
  (axis == "ppt_x" ? effect.x : effect.y) = std::move(track);
  effect.travel_ms = duration;
}

void ReadMotionPath(Node* animation, gfx::Size page, const gfx::RectF& bounds, OfficeDocument::SlideEffect& effect) {
  auto* timing = First(animation->First(P, "cBhvr"), P, "cTn");
  int duration;
  if (!base::StringToInt(Attr(timing, "dur"), &duration) || duration <= 0 || page.IsEmpty()) return;
  const auto path = animation->Attr("path");
  if (base::TrimWhitespaceASCII(path, base::TRIM_ALL).empty()) {
    effect.travel_ms = duration;
    return;
  }
  std::string_view input(path);
  const auto trim = [&] { input = base::TrimWhitespaceASCII(input, base::TRIM_LEADING); };
  auto coordinate = [&](float& value, int extent) {
    trim();
    if (input.starts_with('(')) {
      size_t end = 0, nesting = 0;
      do {
        if (end == input.size() || end >= 4096) return false;
        const char token = input[end++];
        if (token == '(') ++nesting;
        if (token == ')') --nesting;
      } while (nesting);
      auto formula = OfficeDocument::SlideEffect::PositionFormula::Parse(input.substr(0, end));
      auto number = formula ? formula->Evaluate(0., bounds, page) : std::nullopt;
      if (!number || std::abs(*number) > 1000000) return false;
      value = static_cast<float>(*number * extent);
      input.remove_prefix(end);
      trim();
      if (input.starts_with(',')) input.remove_prefix(1);
      return true;
    }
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
  clock.rate = DrawingPercent(node->Attr("spd"), 1, -21475, 21475);
  if (!clock.rate) clock.rate = 1;
  const auto fill = node->Attr("fill");
  if (fill == "remove" || fill == "transition") clock.fill = SlideClock::kRemove;
  else if (fill == "hold") clock.fill = SlideClock::kHold;
  else if (fill == "freeze") clock.fill = SlideClock::kFreeze;
  clock.reverse = Flag(node, "autoRev");
  clock.accel = DrawingPercent(node->Attr("accel"), 0, 0, 1);
  clock.decel = DrawingPercent(node->Attr("decel"), 0, 0, 1);
  if (clock.accel + clock.decel > 1) clock.accel = clock.decel = 0;
  const auto filter = node->Attr("tmFilter");
  if (!filter.empty() && filter.size() <= 4096) {
    for (auto pair : base::SplitStringPiece(filter, ";", base::TRIM_WHITESPACE, base::SPLIT_WANT_ALL)) {
      auto points = base::SplitStringPiece(pair, ",", base::TRIM_WHITESPACE, base::SPLIT_WANT_ALL);
      double time, value;
      if (points.size() != 2 || !base::StringToDouble(points[0], &time) || !base::StringToDouble(points[1], &value) ||
          !(time >= 0 && time <= 1 && value >= 0 && value <= 1) ||
          (!clock.time_filter.empty() && time <= clock.time_filter.back().first)) {
        clock.time_filter.clear();
        break;
      }
      clock.time_filter.emplace_back(time, value);
    }
    if (!clock.time_filter.empty() && (clock.time_filter.front().first != 0 || clock.time_filter.back().first != 1))
      clock.time_filter.clear();
  }
  const auto repeat = node->Attr("repeatCount");
  const auto cap = node->Attr("repeatDur");
  const int cycle = base::ClampMul(simple, clock.reverse ? 2 : 1);
  int count, duration;
  if (repeat == "indefinite" || (repeat.empty() && !cap.empty())) clock.active = INT_MAX;
  else if (base::StringToInt(repeat, &count) && count >= 0)
    clock.active = base::ClampRound(double(cycle) * count / 1000);
  else clock.active = cycle;
  if (base::StringToInt(cap, &duration) && duration >= 0) clock.active = std::min(clock.active, duration);
  if (clock.active != INT_MAX) {
    clock.local_end = clock.active;
    clock.active = base::ClampRound(clock.local_end / std::abs(clock.rate));
  }
  if (!simple) clock.active = 0;
  return clock;
}

std::optional<OfficeDocument::SlideEffect::ColorAnimation> ReadColorAnimation(Node* animation, const SlideColors& colors) {
  auto* behavior = animation->First(P, "cBhvr");
  auto* property = First(First(behavior, P, "attrNameLst"), P, "attrName");
  int duration;
  using Target = OfficeDocument::SlideEffect::ColorAnimation::Target;
  Target target;
  const auto name = base::ToLowerASCII(Value(property));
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

Node* SlideVideoBehavior(Node* item, SlideVideoAction& action, base::TimeDelta& offset) {
  if (item->Is(P, "video") || item->Is(P, "audio")) return item->First(P, "cMediaNode");
  if (!item->Is(P, "cmd") || (!item->Attr("type").empty() && item->Attr("type") != "call")) return nullptr;
  const auto command = base::ToLowerASCII(item->Attr("cmd"));
  if (command.starts_with("playfrom(") && command.ends_with(')')) {
    double seconds;
    if (!base::StringToDouble(std::string_view(command).substr(9, command.size() - 10), &seconds) ||
        !std::isfinite(seconds) || seconds < 0) return nullptr;
    action = SlideVideoAction::kPlayFrom;
    offset = base::Seconds(seconds);
  } else if (command == "pause") action = SlideVideoAction::kPause;
  else if (command == "resume") action = SlideVideoAction::kResume;
  else if (command == "stop") action = SlideVideoAction::kStop;
  else if (command == "togglepause") action = SlideVideoAction::kTogglePause;
  else if (command != "play") return nullptr;
  return item->First(P, "cBhvr");
}

SlideVideoClip ReadSlideMediaClip(const Package& package, const Relationships& links, Node* nv) {
  SlideVideoClip clip;
  if (auto* extensions = First(nv, P, "extLst")) {
    for (auto* entry : extensions->All(P, "ext")) {
      for (const auto& media : entry->children) {
        if (media->uri != "http://schemas.microsoft.com/office/powerpoint/2010/main" || media->Local() != "media") continue;
        auto it = links.find(media->Attr("embed", Ns::kOfficeRel));
        if (it != links.end() && !it->second.external &&
            it->second.type == "http://schemas.microsoft.com/office/2007/relationships/media" &&
            (package.Type(it->second.target).starts_with("audio/") || package.Type(it->second.target).starts_with("video/"))) {
          clip.audio_only = package.Type(it->second.target).starts_with("audio/");
          clip.part = it->second.target;
          for (const auto& trim : media->children) {
            if (trim->uri != media->uri || trim->Local() != "trim") continue;
            auto stamp = [&](const char* attr) -> std::optional<base::TimeDelta> {
              double ms;
              if (!base::StringToDouble(trim->Attr(attr), &ms) || !std::isfinite(ms) || ms < 0) return {};
              return base::Milliseconds(ms);
            };
            clip.start = stamp("st").value_or(base::TimeDelta());
            clip.trim_end = stamp("end").value_or(base::TimeDelta());
          }
        }
      }
    }
  }
  if (clip.part.empty()) {
    auto it = links.find(Attr(First(nv, A, "videoFile"), "link", Ns::kOfficeRel));
    if (it != links.end() && it->second.Is("video") && package.Type(it->second.target).starts_with("video/"))
      clip.part = it->second.target;
  }
  if (clip.part.empty()) {
    auto* wav = First(nv, A, "wavAudioFile");
    auto it = links.find(wav ? wav->Attr("embed", Ns::kOfficeRel) :
        Attr(First(nv, A, "audioFile"), "link", Ns::kOfficeRel));
    if (it != links.end() && !it->second.external && it->second.Is("audio") &&
        package.Type(it->second.target).starts_with("audio/")) {
      clip.part = it->second.target;
      clip.audio_only = true;
    }
  }
  return clip;
}

void ReadSlideBuild(Node* timing, const SlideContent& content, const Package& package, gfx::Size page, OfficeDocument::SlideBuild& build,
                    const std::map<int, OfficeDocument::ShapeInfo>& shape_info, std::vector<SlidePicture>& pictures,
                    base::span<const Block> blocks, size_t block_start) {
  if (!timing) return;
  std::map<int, SlideVideoClip*> video_shapes;
  for (auto& picture : pictures) if (!picture.video.part.empty()) video_shapes.emplace(picture.shape, &picture.video);
  struct TextSpan { int paragraph; size_t first, end, block; };
  std::map<int, std::vector<TextSpan>> text_spans;
  auto index_text = [&] {
    for (size_t i = 0; i < blocks.size(); ++i) {
      const auto& block = blocks[i];
      if (block.shape < 0 || block.slide_body > block_start + i) continue;
      auto& spans = text_spans[block.shape];
      size_t first = spans.empty() ? 0 : spans.back().end + 1;  // Paragraph break.
      size_t length = 0;
      for (const auto& run : block.runs) length += run.text.size();
      spans.push_back({static_cast<int>(block_start + i - block.slide_body), first, first + length, i});
    }
  };
  std::map<std::string, std::set<int>> targets;
  std::map<std::string, Node*> target_nodes;
  std::set<int> diagram_shapes;
  for (const auto& [frame, members] : content.diagrams)
    for (const auto& member : members) diagram_shapes.insert(member.first);
  for (auto [owner, shape] : content.shapes) {
    if (diagram_shapes.contains(shape)) continue;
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
  for (const auto& [frame, members] : content.diagrams)
    for (const auto& [shape, member] : members) targets[frame].insert(shape);
  target_nodes.insert(content.diagram_frames.begin(), content.diagram_frames.end());
  std::map<Node*, int> sound_targets;
  // A media node can be dormant while commands in another sequence control it.
  auto read_video_properties = [&](auto&& self, Node* item) -> void {
    if (item->Is(P, "video") || item->Is(P, "audio")) {
      auto* media = item->First(P, "cMediaNode");
      auto* target = First(First(media, P, "tgtEl"), P, "spTgt");
      auto found = targets.find(Attr(target, "spid"));
      auto* sound = First(First(media, P, "tgtEl"), P, "sndTgt");
      if (sound && item->Is(P, "audio")) {
        auto rel = content.links.find(sound->Attr("embed", Ns::kOfficeRel));
        if (rel != content.links.end() && rel->second.Is("audio") && package.Type(rel->second.target).starts_with("audio/")) {
          int id = -1 - static_cast<int>(sound_targets.size());
          auto& clip = build.sounds[id];
          clip.part = rel->second.target;
          clip.audio_only = true;
          clip.volume = Flag(media, "mute") ? 0.f : DrawingPercent(media->Attr("vol"), 1, 0, 1);
          sound_targets[media] = id;
        }
      }
      if (media && found != targets.end()) for (int shape : found->second) {
        auto clip = video_shapes.find(shape);
        if (clip == video_shapes.end() && item->Is(P, "audio")) {
          auto* owner = target_nodes.at(found->first);
          auto* nv = owner->First(P, owner->Is(P, "pic") ? "nvPicPr" : "nvSpPr");
          auto audio = ReadSlideMediaClip(package, content.links, First(nv, P, "nvPr"));
          if (audio.audio_only) {
            auto inserted = build.sounds.emplace(shape, std::move(audio)).first;
            clip = video_shapes.emplace(shape, &inserted->second).first;
          }
        }
        if (clip != video_shapes.end()) {
          clip->second->narration |= clip->second->audio_only && Flag(item, "isNarration");
          clip->second->full_screen = Flag(item, "fullScrn");
          clip->second->volume = Flag(media, "mute") ? 0.f : DrawingPercent(media->Attr("vol"), 1, 0, 1);
        }
      }
      return;
    }
    for (const auto& child : item->children) self(self, child.get());
  };
  read_video_properties(read_video_properties, timing);
  struct ParagraphBuild {
    bool background = false;
    bool has_ranges = false;
    std::vector<std::pair<int, int>> ranges;
  };
  using BuildKey = std::pair<std::string, std::string>;
  std::map<BuildKey, ParagraphBuild> paragraphs;
  std::map<BuildKey, Node*> chart_builds, diagram_builds;
  std::set<BuildKey> explicit_chart_targets;
  std::map<std::string, Node*> bodies;
  for (const auto& [owner, shape] : content.shapes) {
    auto* body = owner->First(P, "txBody");
    if (body) bodies[Attr(First(First(owner, P, "nvSpPr"), P, "cNvPr"), "id")] = body;
  }
  if (auto* list = timing->First(P, "bldLst")) {
    for (auto* entry : list->All(P, "bldDgm"))
      diagram_builds.emplace(BuildKey{entry->Attr("spid"), entry->Attr("grpId")}, entry);
    for (auto* entry : list->All(P, "bldGraphic")) {
      if (auto* diagram = First(entry->First(P, "bldSub"), A, "bldDgm"))
        diagram_builds.emplace(BuildKey{entry->Attr("spid"), entry->Attr("grpId")}, diagram);
      if (auto* chart = First(entry->First(P, "bldSub"), A, "bldChart"))
        chart_builds.emplace(BuildKey{entry->Attr("spid"), entry->Attr("grpId")}, chart);
    }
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
            const auto event = cond->Attr("evt");
            auto* triggers = event == "onClick" ? &build.triggers : event == "onMouseOver" ? &build.mouse_over :
                             event == "onMouseOut" ? &build.mouse_out : nullptr;
            if (!triggers) continue;
            auto* target = First(First(cond, P, "tgtEl"), P, "spTgt");
            auto it = targets.find(Attr(target, "spid"));
            if (it == targets.end()) continue;
            int delay = 0;
            if (!cond->Attr("delay").empty() && (!base::StringToInt(cond->Attr("delay"), &delay) || delay < 0)) continue;
            for (int shape : it->second) {
              auto entry = (*triggers)[shape].try_emplace(id, delay).first;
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
  if (!paragraphs.empty() || !chart_builds.empty()) {
    std::vector<Node*> pending{timing};
    while (!pending.empty()) {
      auto* node = pending.back();
      pending.pop_back();
      if (node->Is(P, "spTgt") && First(node->First(P, "graphicEl"), A, "chart"))
        explicit_chart_targets.insert(build_key(node));
      if (node->Is(P, "spTgt") && node->First(P, "txEl")) {
        auto it = paragraphs.find(build_key(node));
        if (it != paragraphs.end()) it->second.has_ranges = true;
      }
      for (const auto& child : node->children) pending.push_back(child.get());
    }
  }
  auto common_time = [](Node* item) {
    if (auto* node = item->First(P, "cTn")) return node;
    if (auto* behavior = item->First(P, "cBhvr")) return behavior->First(P, "cTn");
    return First(item->First(P, "cMediaNode"), P, "cTn");
  };
  auto timed_delay = [](Node* condition) -> std::optional<int> {
    if (!condition->Attr("evt").empty() || condition->First(P, "tn") || condition->First(P, "rtn")) return {};
    const auto delay = condition->Attr("delay");
    int ms = 0;
    if (!delay.empty() && (!base::StringToInt(delay, &ms) || ms < 0)) return {};
    return ms;
  };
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
      auto* node = common_time(group.get());
      if (!node) continue;
      bool automatic = false;
      std::optional<int> relative_delay;
      int group_delay = 0;
      if (auto* start = node->First(P, "stCondLst")) {
        for (auto* cond : start->All(P, "cond")) {
          if (auto ms = timed_delay(cond)) relative_delay = std::min(relative_delay.value_or(*ms), *ms);
          if (cond->Attr("evt") == "onBegin" && Attr(First(cond, P, "tn"), "val") == sequence_node->Attr("id")) {
            int delay = Units(cond->Attr("delay"), 1, 0, 0, INT_MAX);
            group_delay = automatic ? std::min(group_delay, delay) : delay;
            automatic = true;
          }
        }
      }
      if (!automatic && relative_delay) group_delay = *relative_delay;
      const int first_step = sequence_id ? 1 : 0;
      const int step = automatic ? first_step : relative_delay ? std::max(first_step, steps) : steps + 1;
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
          auto* child = common_time(item.get());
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
          return clock.rate != 1 || clock.reverse || clock.active != clock.simple || clock.accel || clock.decel || !clock.time_filter.empty();
        });
        // Fill is scoped to the parent's lifetime. Include its clocks even
        // when they do not retime the child, so an inactive parent releases it.
        if (effect.visibility.has_value() || std::ranges::any_of(chain, [&](Node* part) {
              return clocks.at(part).fill != SlideClock::kUnspecified;
            })) first = chain.begin();
        auto has_formula = [](const auto& track) {
          return track && std::ranges::any_of(*track, [](const auto& point) { return bool(point.formula); });
        };
        if (first == chain.end() && !chain.empty() && (has_formula(effect.x) || has_formula(effect.y)))
          first = std::prev(chain.end());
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
        SlideVideoAction action = SlideVideoAction::kPlay;
        base::TimeDelta offset;
        if (auto* media = SlideVideoBehavior(item, action, offset)) {
          auto* time = media->First(P, "cTn");
          auto target = targets.find(Attr(First(media->First(P, "tgtEl"), P, "spTgt"), "spid"));
          if (time && starts.contains(time) && sound_targets.contains(media)) {
            build.video_cues.push_back({sound_targets.at(media), sequence_id, step, starts.at(time), action, offset, false});
            steps = std::max(step, steps);
          }
          if (time && starts.contains(time) && target != targets.end()) for (int shape : target->second) {
            if (!video_shapes.contains(shape)) continue;
            build.video_cues.push_back({shape, sequence_id, step, starts.at(time), action, offset,
                item->Is(P, "video") ? Flag(item, "fullScrn") : video_shapes.at(shape)->full_screen});
            steps = std::max(step, steps);
          }
          return;
        }
        if (item->Is(P, "anim") || item->Is(P, "animMotion")) {
          if (item->Is(P, "animMotion")) {
            gfx::RectF motion_bounds;
            auto* target = First(First(item->First(P, "cBhvr"), P, "tgtEl"), P, "spTgt");
            if (auto group = targets.find(Attr(target, "spid")); group != targets.end())
              for (int id : group->second)
                if (auto it = shape_info.find(id); it != shape_info.end()) motion_bounds.Union(it->second.bounds);
            ReadMotionPath(item, page, motion_bounds, effect);
          } else ReadPositionAnimation(item, effect);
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
            x |= base::EqualsCaseInsensitiveASCII(name->Value(), "ScaleX");
            y |= base::EqualsCaseInsensitiveASCII(name->Value(), "ScaleY");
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
                return base::EqualsCaseInsensitiveASCII(name->Value(), "style.visibility");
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
            else if (filter == "blinds(horizontal)") effect.wipe = Wipe::kBlindsHorizontal;
            else if (filter == "blinds(vertical)") effect.wipe = Wipe::kBlindsVertical;
            else if (filter == "checkerboard(across)") effect.wipe = Wipe::kCheckerAcross;
            else if (filter == "checkerboard(down)") effect.wipe = Wipe::kCheckerDown;
            if (effect.wipe != Wipe::kNone) effect.wipe_ms = duration;
            if (auto it = starts.find(timing); it != starts.end()) effect.start_ms = it->second;
          }
        }
        if ((effect.visibility.has_value() || visibility_effect || effect.travel_ms || effect.color || effect.rotation || effect.scale) && item->Is(P, "spTgt")) {
          auto* behavior = item->parent ? item->parent->parent.get() : nullptr;
          // A start condition can target a different shape than the behavior.
          if (!behavior || !behavior->Is(P, "cBhvr")) return;
          effect.additive_sum = behavior->Attr("additive") == "sum";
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
          auto store_effect = [&](int shape, int from, int to, int click) {
            auto [it, added] = effects.try_emplace({shape, from, to, click, effect.start_ms, effect.exit,
                                                  effect.travel_ms || effect.chart_part || effect.text_iteration || effect.clocks || effect.color || effect.wipe_ms || effect.visibility.has_value() || effect.rotation || effect.scale ? ++serial : 0}, effect);
            auto& target = it->second;
            target.fade_ms = std::max(target.fade_ms, effect.fade_ms);
            target.travel_ms = std::max(target.travel_ms, effect.travel_ms);
            target.motion_only &= effect.motion_only;
            if (effect.x) target.x = effect.x;
            if (effect.y) target.y = effect.y;
          };
          Node* iteration = nullptr;
          if (effect.fade_ms) {
            for (auto* ancestor = behavior->First(P, "cTn"); ancestor && !iteration; ancestor = ancestor->parent.get())
              iteration = First(ancestor, P, "iterate");
          }
          auto add = [&](int shape, int from, int to, int click) {
            const auto type = Attr(iteration, "type");
            if ((type != "wd" && type != "lt") || from == OfficeDocument::kShapeBackground || effect.chart_part) {
              store_effect(shape, from, to, click);
              return;
            }
            int interval = 0;
            if (auto* percent = iteration->First(P, "tmPct"))
              interval = base::ClampRound(effect.fade_ms * DrawingPercent(percent->Attr("val"), 0, 0, 1000));
            else if (!base::StringToInt(Attr(iteration->First(P, "tmAbs"), "val"), &interval) || interval < 0)
              interval = 0;
            if (text_spans.empty()) index_text();
            auto found = text_spans.find(shape);
            if (found == text_spans.end()) { store_effect(shape, from, to, click); return; }
            using Units = OfficeDocument::SlideEffect::TextIteration;
            std::vector<std::pair<int, std::shared_ptr<Units>>> paragraphs_to_play;
            size_t count = 0;
            for (const auto& span : found->second) {
              if (from >= 0 && (span.paragraph < from || span.paragraph > to)) continue;
              const auto text = blocks[span.block].Text();
              base::i18n::BreakIterator iter(text, type == "wd" ? base::i18n::BreakIterator::BREAK_WORD :
                                                                  base::i18n::BreakIterator::BREAK_CHARACTER);
              if (!iter.Init()) continue;
              auto units = std::make_shared<Units>();
              while (iter.Advance()) {
                if (type == "wd" && !iter.IsWord() && !units->empty()) units->back().first.set_end(iter.pos());
                else units->emplace_back(gfx::Range(iter.prev(), iter.pos()), 0);
              }
              if (!units->empty()) {
                count += units->size();
                paragraphs_to_play.emplace_back(span.paragraph, std::move(units));
              }
            }
            size_t index = 0;
            for (auto& [paragraph, units] : paragraphs_to_play) {
              for (auto& [range, delay] : *units) {
                delay = base::ClampMul(Flag(iteration, "backwards") ? count - 1 - index : index, interval);
                ++index;
                effect.last_iteration_ms = std::max(effect.last_iteration_ms, delay);
              }
              effect.text_iteration = units;
              store_effect(shape, paragraph, paragraph, click);
              effect.last_iteration_ms = 0;
            }
            effect.text_iteration.reset();
          };
          auto group = paragraphs.find(build_key(item));
          if (auto diagram = content.diagrams.find(item->Attr("spid")); diagram != content.diagrams.end()) {
            auto* part = First(item->First(P, "graphicEl"), A, "dgm");
            auto spec = diagram_builds.find(build_key(item));
            auto mode = spec == diagram_builds.end() ? std::string() : spec->second->Attr("bld");
            if (mode == "depthByNode") mode = "one";
            else if (mode == "breadthByNode") mode = "lvlOne";
            else if (mode == "breadthByLvl") mode = "lvlAtOnce";
            if (part || mode == "depthByBranch" || mode == "one" || mode == "lvlOne" || mode == "lvlAtOnce") {
              std::map<std::pair<int, int>, int> steps_by_key;
              auto order = [&](const SlideContent::DiagramMember& member) {
                if (mode == "depthByBranch") return std::pair{0, std::max(0, member.branch)};
                return std::pair{mode == "one" ? 0 : member.level, mode == "lvlAtOnce" ? 0 : member.order};
              };
              for (const auto& [shape, member] : diagram->second)
                if (member.order >= 0 && (mode != "depthByBranch" || member.branch >= 0)) steps_by_key.try_emplace(order(member));
              int n = 0;
              for (auto& [key, cue] : steps_by_key) cue = n++;
              for (const auto& [shape, member] : diagram->second) {
                int cue = 0;
                if (part) {
                  const auto id = part->Attr("id");
                  if (!id.empty() && id != member.drawing && id != member.semantic) continue;
                } else if (member.order >= 0 && (mode != "depthByBranch" || member.branch >= 0)) {
                  cue = steps_by_key.at(order(member));
                  if (Flag(spec->second, "rev")) cue = n - 1 - cue;
                }
                add(shape, -1, -1, cue);
              }
              return;
            }
          }
          for (int shape : shapes->second) {
            if (auto found = content.charts.find(shape); found != content.charts.end()) {
              const auto& model = *found->second;
              const int series = int(model.series.size()), categories = int(model.categories.size());
              auto add_part = [&](int s, int c, int click) {
                effect.chart_part.emplace(s, c);
                add(shape, -1, -1, click);
                effect.chart_part.reset();
              };
              if (auto* chart = First(item->First(P, "graphicEl"), A, "chart")) {
                const auto type = chart->Attr("bldStep");
                int s = -1, c = -1;
                if (type == "gridLegend") { add_part(-2, -2, 0); continue; }
                if ((type == "series" || type == "ptInSeries" || type == "ptInCategory") &&
                    (!base::StringToInt(chart->Attr("seriesIdx"), &s) || s < 0 || s >= series)) continue;
                if ((type == "category" || type == "ptInSeries" || type == "ptInCategory") &&
                    (!base::StringToInt(chart->Attr("categoryIdx"), &c) || c < 0 || c >= categories)) continue;
                add_part(s, c, 0);
                continue;
              }
              const auto key = build_key(item);
              auto spec = chart_builds.find(key);
              if (spec != chart_builds.end() && !explicit_chart_targets.contains(key)) {
                const auto mode = spec->second->Attr("bld");
                const bool by_series = mode == "series" || mode == "seriesEl";
                const bool elements = mode == "seriesEl" || mode == "categoryEl";
                if (by_series || mode == "category" || elements) {
                  int click = 0;
                  if (Flag(spec->second, "animBg")) add_part(-2, -2, click++);
                  if (elements) {
                    std::vector<std::pair<int, int>> points;
                    for (int s = 0; s < series; ++s)
                      for (int c = 0; c < int(model.series[s].values.size()); ++c)
                        points.emplace_back(s, c);
                    if (!by_series) std::ranges::stable_sort(points, {}, &std::pair<int, int>::second);
                    for (const auto& [s, c] : points) add_part(s, c, click++);
                  } else {
                    for (int n = 0; n < (by_series ? series : categories); ++n)
                      add_part(by_series ? n : -1, by_series ? -1 : n, click++);
                  }
                  continue;
                }
              }
            }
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
      collect(collect, group.get(), false, {});
      for (const auto& [key, effect] : effects) {
        auto [shape, first, last, offset, start_ms, exit, behavior] = key;
        int click = base::ClampAdd(step, offset);
        build.animations.push_back({shape, first, last, click, effect, sequence_id});
        steps = std::max(steps, click);
      }
    }
  }
  if (video_shapes.empty() && sound_targets.empty()) return;
  std::set<int> sequenced;
  for (const auto& cue : build.video_cues)
    if (cue.action == SlideVideoAction::kPlay || cue.action == SlideVideoAction::kPlayFrom)
      sequenced.insert(cue.shape);
  auto standalone = [&](auto&& self, Node* item, int delay) -> void {
    if (auto* common = common_time(item)) {
      const auto kind = common->Attr("nodeType");
      if (kind == "mainSeq" || kind == "interactiveSeq") return;
      if (auto* list = common->First(P, "stCondLst")) {
        std::optional<int> earliest;
        for (auto* condition : list->All(P, "cond"))
          if (auto ms = timed_delay(condition)) earliest = std::min(earliest.value_or(*ms), *ms);
        if (!earliest) return;
        delay = base::ClampAdd(delay, *earliest);
      }
      SlideVideoAction action = SlideVideoAction::kPlay;
      base::TimeDelta offset;
      if (auto* media = SlideVideoBehavior(item, action, offset)) {
        auto* target = First(media->First(P, "tgtEl"), P, "spTgt");
        auto it = targets.find(Attr(target, "spid"));
        if (sound_targets.contains(media) && !sequenced.contains(sound_targets.at(media)))
          build.video_cues.push_back({sound_targets.at(media), 0, 0, delay, action, offset, false});
        if (it != targets.end()) for (int shape : it->second)
          if (video_shapes.contains(shape) && ((!item->Is(P, "video") && !item->Is(P, "audio")) || !sequenced.contains(shape)))
            build.video_cues.push_back({shape, 0, 0, delay, action, offset,
                item->Is(P, "video") ? Flag(item, "fullScrn") : video_shapes.at(shape)->full_screen});
        return;
      }
      item = common->First(P, "childTnLst");
      if (!item) return;
    }
    for (const auto& child : item->children) self(self, child.get(), delay);
  };
  if (auto* list = timing->First(P, "tnLst")) standalone(standalone, list, 0);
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
    if (auto* warp = First(properties, A, "prstTxWarp")) {
      const auto preset = warp->Attr("prst");
      using Shape = Block::TextWarp::Shape;
      const bool arch = preset == "textArchUp" || preset == "textArchDown" || preset == "textCircle";
      block.slide_warp.reset();
      const bool curve = preset == "textCurveUp" || preset == "textCurveDown";
      if (arch || curve || preset == "textWave1" || preset == "textWave2" || preset == "textWave4") {
        Shape kind = preset == "textCurveUp" ? Shape::kCurveUp : preset == "textCurveDown" ? Shape::kCurveDown :
                     preset == "textWave4" ? Shape::kWave4 : preset == "textCircle" ? Shape::kCircle : preset == "textArchDown" ? Shape::kArchDown :
                     preset == "textArchUp" ? Shape::kArchUp : preset == "textWave2" ? Shape::kWave2 : Shape::kWave1;
        Block::TextWarp value{kind, arch ? (kind == Shape::kArchDown ? 0 : 10800000) : curve ? 45977 : kind == Shape::kWave4 ? 6250 : 12500, 0};
        if (auto* adjustments = warp->First(A, "avLst")) for (auto* guide : adjustments->All(A, "gd")) {
          const auto formula = guide->Attr("fmla");
          int n;
          if (!formula.starts_with("val ") || !base::StringToInt(std::string_view(formula).substr(4), &n)) continue;
          const auto name = guide->Attr("name");
          if (arch && name == "adj") value.adjust = std::clamp(n, 0, 21599999);
          if (curve && name == "adj") value.adjust = std::clamp(n, 0, 56338);
          if (!arch && !curve && name == "adj1") value.adjust = std::clamp(n, 0, kind == Shape::kWave4 ? 12500 : 20000);
          if (!arch && name == "adj2") value.phase = std::clamp(n, -10000, 10000);
        }
        value.full_height = paragraph && paragraph->parent && paragraph->parent->First(A, "p") == paragraph &&
                            paragraph->parent->All(A, "p").size() == 1;
        block.slide_warp = value;
      }
    }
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
      block.normal_autofit_scale = block.slide_font_scale;
      block.slide_line_reduction = DrawingPercent(Attr(fit, "lnSpcReduction"), 0, 0, 1);
    } else if (First(properties, A, "noAutofit") || First(properties, A, "spAutoFit")) {
      block.fit_shape_to_text = First(properties, A, "spAutoFit") != nullptr;
      block.normal_autofit_scale.reset();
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
      if (!content.fixed_objects && !model.doc->sections.empty()) {
        for (const auto& child : owner->children) {
          auto* properties = First(child.get(), P, "cNvPr");
          if (!properties) continue;
          std::string type = "shape";
          if (owner->Is(P, "grpSp")) type = "group";
          else if (owner->Is(P, "pic")) type = "picture";
          else if (owner->Is(P, "cxnSp")) type = "connector";
          else if (owner->Is(P, "graphicFrame")) {
            auto* data = First(First(owner, A, "graphic"), A, "graphicData");
            type = "graphic";
            if (First(data, A, "tbl")) type = "table";
            else if (Attr(data, "uri").contains("chart")) type = "chart";
          } else if (Flag(First(child.get(), P, "cNvSpPr"), "txBox")) type = "textBox";
          model.doc->slide_shapes.emplace(entry->second, OfficeDocument::ShapeInfo{
              model.doc->sections.size() - 1, properties->Attr("name"), std::move(type),
              matrix.MapRect(gfx::RectF(block.bounds)), false,
              Attr(First(First(owner, P, "spPr"), A, "prstGeom"), "prst")});
          break;
        }
      }
    }
    block.shape = entry->second;
    if (inserted && (owner->Is(P, "sp") || owner->Is(P, "pic")) && rect.transform && !content.fixed_objects)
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

std::optional<WordShading> SlidePattern(Node* node, const SlideColors& colors, std::optional<uint32_t> placeholder) {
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
    if (name == "dashHorz" || name == "dashVert") {
      result.pattern = WordShading::kTile;
      result.tile = name == "dashHorz" ? 0x000000f00000000fULL : 0x1010101001010101ULL;
    } else if (name == "dnDiag" || (name != "dashDnDiag" && name.ends_with("DnDiag"))) result.pattern = WordShading::kDown;
    else if (name == "upDiag" || (name != "dashUpDiag" && name.ends_with("UpDiag"))) result.pattern = WordShading::kUp;
    else if (name == "horz" || name.ends_with("Horz")) result.pattern = WordShading::kHorizontal;
    else if (name == "vert" || name.ends_with("Vert")) result.pattern = WordShading::kVertical;
    else {
      // A preset tile can be reused by the shape and slide-background painters.
      // Each byte describes one horizontal row, starting at its low bit.
      static constexpr std::pair<std::string_view, std::array<uint8_t, 8>> tiles[] = {
        {"smConfetti", {0x21,0x04,0x40,0x12,0x80,0x08,0x42,0x10}},
        {"lgConfetti", {0x03,0x03,0x60,0x60,0x0c,0x0c,0xc0,0xc0}},
        {"smCheck", {0x33,0x33,0xcc,0xcc,0x33,0x33,0xcc,0xcc}},
        {"lgCheck", {0x0f,0x0f,0x0f,0x0f,0xf0,0xf0,0xf0,0xf0}},
        {"smGrid", {0xff,0x11,0x11,0x11,0xff,0x11,0x11,0x11}},
        {"lgGrid", {0xff,1,1,1,1,1,1,1}}, {"dotGrid", {0x11,0,0,0,0x11,0,0,0}},
        {"dotDmnd", {0x11,0,0x44,0,0x11,0,0x44,0}},
        {"openDmnd", {0x10,0x28,0x44,0x82,0x01,0x82,0x44,0x28}},
        {"solidDmnd", {0x10,0x38,0x7c,0xfe,0xff,0xfe,0x7c,0x38}},
        {"horzBrick", {0xff,1,1,1,0xff,0x10,0x10,0x10}},
        {"diagBrick", {0x11,0x22,0x44,0x88,0x11,0x2a,0x44,0xa8}},
        {"dashDnDiag", {1,2,4,0,0x10,0x20,0x40,0}},
        {"dashUpDiag", {0x80,0x40,0x20,0,8,4,2,0}},
        {"zigZag", {0x01,0x82,0x44,0x28,0x10,0x28,0x44,0x82}},
        {"wave", {0,0x83,0x44,0x38,0,0x38,0x44,0x83}},
        {"plaid", {0xff,0xff,0x33,0x33,0xff,0x33,0x33,0x33}},
        {"trellis", {0x99,0x5a,0x3c,0xff,0x99,0xa5,0xc3,0xff}},
        {"weave", {0x81,0x42,0x24,0x18,0x18,0x24,0x42,0x81}},
        {"divot", {0,0x05,0x02,0,0,0x50,0x20,0}},
        {"shingle", {0xff,0x10,0x08,0x04,0xff,1,0x80,0x40}},
        {"sphere", {0x3c,0x42,0x81,0x91,0xa1,0xc1,0x42,0x3c}},
      };
      auto tile = std::ranges::find(tiles, name, [](const auto& item) { return item.first; });
      if (tile == std::end(tiles)) return {};
      result.pattern = WordShading::kTile;
      for (size_t row = 0; row < tile->second.size(); ++row)
        result.tile |= uint64_t(tile->second[row]) << (8 * row);
    }
  }
  return result;
}

struct GroupPaint {
  std::shared_ptr<const SlidePictureFill> picture;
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


constexpr std::string_view kDiagramShape = "http://schemas.microsoft.com/office/drawing/2008/diagram";

Node* DiagramChild(Node* node, std::string_view local) {
  if (node) for (const auto& child : node->children)
    if (child->uri == kDiagramShape && child->Local() == local) return child.get();
  return nullptr;
}

struct DiagramBindings {
  std::string data_path, drawing_path;
  std::map<std::string, Node*> bodies, shape_points;
  bool writable_fills = true;
};

// Resolve the named equalities of a composite layout in its local coordinate
// system. Absolute lengths in a diagram constraint are in millimetres.
using DiagramDimension = std::pair<std::string, std::string>;

std::map<DiagramDimension, double> DiagramDimensions(Node* constraints, gfx::SizeF size,
    const std::map<DiagramDimension, double>& natural = {}, bool font_sizes = false) {
  struct Constraint {
    std::string op;
    DiagramDimension source;
    double factor;
    std::optional<double> literal;
  };
  using Key = DiagramDimension;
  std::map<Key, std::vector<Constraint>> rules;
  std::map<std::string, double> parent{{"w", size.width()}, {"h", size.height()}, {"l", 0}, {"t", 0},
      {"r", size.width()}, {"b", size.height()}, {"ctrX", size.width()/2}, {"ctrY", size.height()/2}};
  std::set<std::string> names;
  if (constraints) for (const auto& c : constraints->children) {
    const auto name = c->Attr("forName"), dim = c->Attr("type"), op = c->Attr("op");
    const bool limit = op == "gte" || op == "lte";
    if (c->Local() != "constr" || (font_sizes ? dim != "primFontSz" && dim != "secFontSz" : !parent.contains(dim)) ||
        (limit ? !font_sizes && dim != "w" && dim != "h" : !op.empty() && op != "equ")) continue;
    if (name.empty() && ((!limit && !font_sizes) || (!c->Attr("for").empty() && c->Attr("for") != "self"))) continue;
    auto ref = c->Attr("refType");
    auto literal = ParseSheetNumber(c->Attr("val"));
    if (literal) *literal *= font_sizes ? 100. : 96. / 25.4;
    rules[{name, dim}].push_back({op, {c->Attr("refForName"), ref.empty() ? dim : ref},
                                  ParseSheetNumber(c->Attr("fact")).value_or(1.), literal});
    if (!name.empty()) names.insert(name);
  }
  std::map<Key, double> values;
  std::set<Key> resolving, unavailable;
  auto resolve = [&](auto& self, const Key& key, unsigned depth) -> std::optional<double> {
    if (auto it = values.find(key); it != values.end()) return it->second;
    if (depth > 64 || unavailable.contains(key) || !resolving.insert(key).second) return {};
    const auto& [name, dim] = key;
    std::optional<double> value, lower, upper;
    if (name.empty() && parent.contains(dim)) value = parent.at(dim);
    if (auto it = rules.find(key); it != rules.end()) for (const auto& rule : it->second) {
      auto v = rule.literal;
      if (!v) {
        v = rule.source == key ? value : self(self, rule.source, depth+1);
        if (v) *v *= rule.factor;
      }
      if (!v || !std::isfinite(*v) || std::abs(*v) >= 1e8) continue;
      if (rule.op == "gte") lower = std::max(lower.value_or(*v), *v);
      else if (rule.op == "lte") upper = std::min(upper.value_or(*v), *v);
      else value = v;
    }
    if (!value && !name.empty() && (dim == "w" || dim == "h")) {
      const bool x = dim == "w";
      auto l = self(self, {name, x ? "l" : "t"}, depth+1);
      auto r = self(self, {name, x ? "r" : "b"}, depth+1);
      auto c = self(self, {name, x ? "ctrX" : "ctrY"}, depth+1);
      if (l && r) value = *r - *l;
      else if (l && c) value = 2 * (*c - *l);
      else if (r && c) value = 2 * (*r - *c);
    }
    if (auto it = natural.find(key); it != natural.end()) {
      if (!value) value = it->second;
      else if (font_sizes) value = std::min(*value, it->second);
    }
    if (upper) value = std::min(value.value_or(*upper), *upper);
    if (lower) value = std::max(value.value_or(*lower), *lower);
    resolving.erase(key);
    if (value && (!lower || !upper || *lower <= *upper)) return values[key] = *value;
    unavailable.insert(key);
    return {};
  };
  for (const auto& [key, rules_for_key] : rules) resolve(resolve, key, 0);
  if (!font_sizes) for (const auto& name : names)
    for (const auto& [dim, ignored] : parent) resolve(resolve, {name, dim}, 0);
  return values;
}

std::map<std::string, gfx::RectF> CompositeBounds(Node* constraints, gfx::SizeF size) {
  auto dimensions = DiagramDimensions(constraints, size);
  std::set<std::string> names;
  for (const auto& [key, value] : dimensions) if (!key.first.empty()) names.insert(key.first);
  auto lookup = [&](const std::string& name, const char* dim) -> std::optional<double> {
    auto it = dimensions.find({name, dim});
    return it == dimensions.end() ? std::nullopt : std::optional(it->second);
  };
  std::map<std::string, gfx::RectF> rectangles;
  for (const auto& name : names) {
    auto axis = [&](const char* near, const char* far, const char* center, const char* extent)
        -> std::optional<std::pair<double, double>> {
      auto l = lookup(name, near), r = lookup(name, far), c = lookup(name, center), w = lookup(name, extent);
      if (!w || *w <= 0) return {};
      if (!l && c) l = *c - *w / 2;
      if (!l && r) l = *r - *w;
      return std::pair{l.value_or(0.), *w};
    };
    auto x = axis("l", "r", "ctrX", "w"), y = axis("t", "b", "ctrY", "h");
    if (x && y) rectangles.emplace(name, gfx::RectF(x->first, y->first, x->second, y->second));
  }
  return rectangles;
}

// Use the semantic model when the producer omitted the optional drawing cache.
Node* LayoutDiagramData(Model& model, Node* data, Node* definition, Node* colors, Node* quick_style, const SlideColors& theme, gfx::SizeF size) {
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
  std::map<std::string, std::string> parent_of;
  if (auto* connections = child(data, "cxnLst")) {
    for (const auto& edge : connections->children) {
      const auto type = edge->Attr("type"), from = edge->Attr("srcId"), to = edge->Attr("destId");
      if ((!type.empty() && type != "parOf") || !nodes.contains(from) || !nodes.contains(to) || !parent_of.try_emplace(to, from).second) continue;
      unsigned index = 0;
      base::StringToUint(edge->Attr("srcOrd"), &index);
      children[from].emplace_back(index, to);
    }
  }
  for (auto& [id, edges] : children) std::stable_sort(edges.begin(), edges.end(),
      [](const auto& left, const auto& right) { return left.first < right.first; });
  std::vector<std::pair<std::string, int>> pending;
  for (auto it = order.rbegin(); it != order.rend(); ++it)
    if (!parent_of.contains(*it)) pending.emplace_back(*it, 0);
  struct Population {
    int position = 1, siblings = 1, child_nodes = 0, descendant_nodes = 0;
  };
  std::map<Node*, Population> population;
  std::vector<Node*> visited;
  Node* root_point = nullptr;
  std::vector<std::pair<Node*, int>> rows;
  while (!pending.empty()) {
    auto [id, depth] = std::move(pending.back());
    pending.pop_back();
    auto* point = nodes.at(id);
    visited.push_back(point);
    if (!root_point || point->Attr("type") == "doc") root_point = point;
    if (auto* body = child(point, "t"); body && point->Attr("type") != "doc" && body->First(A, "p")) {
      rows.emplace_back(body, depth);
      ++depth;
    }
    auto it = children.find(id);
    if (it != children.end()) for (auto e = it->second.rbegin(); e != it->second.rend(); ++e)
      pending.emplace_back(e->second, depth);
  }
  if (rows.empty()) return nullptr;
  for (auto it = visited.rbegin(); it != visited.rend(); ++it) {
    auto* point = *it;
    auto& group = population[point];
    auto found = children.find(point->Attr("modelId"));
    if (found == children.end()) continue;
    int count = 0;
    for (const auto& [index, id] : found->second) {
      auto* member = nodes.at(id);
      auto& item = population[member];
      const auto type = member->Attr("type");
      if (type.empty() || type == "node") item.position = ++count;
      group.descendant_nodes += item.descendant_nodes;
    }
    group.child_nodes = count;
    group.descendant_nodes += count;
    for (const auto& edge : found->second) population[nodes.at(edge.second)].siblings = count;
  }
  auto tree = std::make_unique<Node>();
  tree->name = "dsp:spTree";
  tree->uri = kDiagramShape;
  auto* layout = child(definition, "layoutNode");
  auto direction_var = [&](Node* vars) { return Attr(child(vars, "dir"), "val"); };
  std::string diagram_direction = direction_var(child(layout, "varLst"));
  if (diagram_direction.empty()) diagram_direction = "norm";
  for (const auto& pt : points->children) {
    auto* props = child(pt.get(), "prSet");
    if (pt->Attr("type") != "doc" && (pt->Attr("type") != "pres" ||
        Attr(props, "presName") != Attr(layout, "name"))) continue;
    const auto value = direction_var(child(props, "presLayoutVars"));
    if (value == "rev" || value == "norm") { diagram_direction = value; break; }
  }
  auto choose = [&](Node* choice, Node* context) -> Node* {
    for (const auto& branch : choice->children) {
      if (branch->Local() == "else") return branch.get();
      if (branch->Local() != "if") continue;
      const auto func = branch->Attr("func"), op = branch->Attr("op"), val = branch->Attr("val");
      if (func == "var" && branch->Attr("arg") == "dir") {
        if (op != "equ" && op != "neq") return nullptr;
        if ((val == diagram_direction) == (op == "equ")) return branch.get();
        continue;
      }
      if (func == "var" && (branch->Attr("arg") == "orgChart" || branch->Attr("arg") == "hierBranch")) {
        if (op != "equ" && op != "neq") return nullptr;
        const auto arg = branch->Attr("arg");
        auto* setting = child(child(child(context, "prSet"), "presLayoutVars"), arg);
        for (auto* scope = choice; !setting && scope; scope = scope->parent.get())
          if (scope->Local() == "layoutNode") setting = child(child(scope, "varLst"), arg);
        const bool equal = arg == "orgChart" ? Flag(setting, "val") == (val == "1" || val == "true") :
                           (setting ? setting->Attr("val") : "std") == val;
        if (equal == (op == "equ")) return branch.get();
        continue;
      }
      const auto axis = branch->Attr("axis"), type = branch->Attr("ptType");
      if ((!type.empty() && type != "node") || !context) return nullptr;
      const auto& group = population.at(context);
      int actual, expected;
      if (!base::StringToInt(val, &expected)) return nullptr;
      if (func == "cnt" && axis == "des") actual = group.descendant_nodes;
      else if (func == "cnt" && axis == "ch") actual = group.child_nodes;
      else if (func == "cnt" && axis == "self") actual = 1;
      else if (func == "pos" && (axis.empty() || axis == "self")) actual = group.position;
      else if ((func == "posOdd" || func == "posEven") && (axis.empty() || axis == "self"))
        actual = (group.position % 2) == int(func == "posOdd");
      else if (func == "revPos" && (axis.empty() || axis == "self")) actual = group.siblings - group.position + 1;
      else return nullptr;
      if ((op == "equ" && actual == expected) || (op == "neq" && actual != expected) ||
          (op == "gt" && actual > expected) || (op == "gte" && actual >= expected) ||
          (op == "lt" && actual < expected) || (op == "lte" && actual <= expected)) return branch.get();
    }
    return nullptr;
  };
  auto selected_child = [&](auto& self, Node* owner, std::string_view name, Node* context) -> Node* {
    if (!owner) return nullptr;
    for (const auto& item : owner->children) {
      if (item->uri != data->uri) continue;
      if (item->Local() == name) return item.get();
      if (item->Local() == "choose")
        if (auto* match = self(self, choose(item.get(), context), name, context)) return match;
    }
    return nullptr;
  };
  auto* algorithm = selected_child(selected_child, layout, "alg", root_point);
  auto hierarchy_algorithm = [&](auto& self, Node* part) -> Node* {
    if (!part || part->uri != data->uri) return nullptr;
    if (part->Local() == "choose") return self(self, choose(part, root_point));
    if (part->Local() == "alg" && (part->Attr("type") == "hierRoot" || part->Attr("type") == "hierChild")) return part;
    for (const auto& node : part->children)
      if (auto* found = self(self, node.get())) return found;
    return nullptr;
  };
  auto* org_algorithm = hierarchy_algorithm(hierarchy_algorithm, layout);
  const bool linear = !org_algorithm && Attr(algorithm, "type") == "lin";
  const bool snake = !org_algorithm && Attr(algorithm, "type") == "snake";
  const bool cycle = !org_algorithm && Attr(algorithm, "type") == "cycle" &&
      std::ranges::all_of(rows, [&](const auto& row) { return row.second == rows.front().second; });
  std::string direction, preset;
  double spacing = .15;
  bool connectors = false;
  Node* main_style = nullptr;
  Node* connector_style = nullptr;
  if (linear || cycle || snake || org_algorithm) {
    for (const auto& param : (org_algorithm ? org_algorithm : algorithm)->children)
      if (param->Local() == "param" && param->Attr("type") == "linDir") direction = param->Attr("val");
    if (auto* constraints = selected_child(selected_child, layout, "constrLst", root_point)) for (const auto& constraint : constraints->children) {
      if (constraint->Attr("type") == "sp" || constraint->Attr("type") == "sibSp")
        if (auto factor = ParseSheetNumber(constraint->Attr("fact"))) spacing = std::clamp(*factor, 0., 4.);
    }
    auto read_shapes = [&](auto& self, Node* node) -> void {
      if (!node || node->uri != data->uri) return;
      if (node->Local() == "choose") { self(self, choose(node, root_point)); return; }
      if (node->Local() == "alg" && node->Attr("type") == "conn") connectors = true;
      if (node->Local() == "shape") {
        const auto type = node->Attr("type");
        Node* owner = node->parent.get();
        while (owner && owner->Local() != "layoutNode") owner = owner->parent.get();
        if (type == "conn") { connectors = true; connector_style = owner; }
        else if (preset.empty() && !type.empty() && PresetShape(type)) { preset = type; main_style = owner; }
      }
      for (const auto& part : node->children) self(self, part.get());
    };
    read_shapes(read_shapes, layout);
  }
  const bool horizontal = linear && direction != "fromT" && direction != "fromB";
  const bool reverse = direction == "fromR" || direction == "fromB";
  const double length = horizontal ? size.width() : size.height();
  const double step = length / (rows.size() + (linear ? spacing : 0.) * (rows.size() - 1));
  const double gap = linear ? step * spacing : 0.;
  // Some list templates lay out siblings horizontally and place each caption
  // above a nested horizontal list. A parent spans the leaves of its subtree.
  std::vector<gfx::RectF> hierarchy;
  bool org_sideways = false;
  auto* each = selected_child(selected_child, layout, "forEach", root_point);
  auto* nested_layout = child(each, "layoutNode");
  auto* nested_alg = selected_child(selected_child, nested_layout, "alg", rows.front().first->parent.get());
  std::string nested_direction;
  if (nested_alg && nested_alg->Attr("type") == "lin") for (const auto& param : nested_alg->children)
    if (param->Attr("type") == "linDir") nested_direction = param->Attr("val");
  struct NodeLayout {
    Node* children = nullptr;
    std::string shape;
    Node* style_layout = nullptr;
    std::optional<double> after, below;
  };
  std::vector<NodeLayout> node_layouts(rows.size());
  if (linear && nested_layout) {
    // Resolve the named spacer sizes used by list templates. A spacer is
    // allocated only when its layout node is selected for this data point.
    const auto dimensions = DiagramDimensions(selected_child(selected_child, layout, "constrLst", root_point), size);
    std::map<std::string, Node*> iterations;
    std::vector<Node*> scope;
    for (size_t i = 0; i < rows.size(); ++i) {
      auto [body, depth] = rows[i];
      scope.resize(depth + 1);
      auto* node = depth ? scope[depth - 1] : nested_layout;
      auto* point = body->parent.get();
      auto& style = node_layouts[i];
      auto collect = [&](auto& self, Node* part, bool sibling, bool active) -> void {
        if (!part || part->uri != data->uri) return;
        const auto tag = part->Local();
        if (tag == "choose") {
          auto* selected = active ? choose(part, point) : nullptr;
          for (const auto& branch : part->children)
            if (branch->Local() == "if" || branch->Local() == "else")
              self(self, branch.get(), sibling, branch.get() == selected);
          return;
        }
        if (tag == "forEach") {
          auto name = part->Attr("name"), ref = part->Attr("ref");
          if (!name.empty()) iterations.try_emplace(name, part);
          if (!ref.empty()) {
            auto iter = iterations.find(ref);
            if (iter == iterations.end() || iter->second->Attr("axis") != "ch") return;
            part = iter->second;
          }
          if (part->Attr("axis") == "ch") {
            if (active) style.children = child(part, "layoutNode");
            return;
          }
          if (part->Attr("axis") != "followSib" || part->Attr("ptType") != "sibTrans") return;
          sibling = true;
        }
        if (tag == "layoutNode" && Attr(child(part, "alg"), "type") == "sp") {
          auto dim = dimensions.find({part->Attr("name"), sibling ? "w" : "h"});
          if (dim != dimensions.end()) {
            auto& gap = sibling ? style.after : style.below;
            if (active || !gap) gap = active ? std::clamp(dim->second, 0., double(sibling ? size.width() : size.height())) : 0.;
          }
          return;
        }
        if (tag == "shape" && active && style.shape.empty()) {
          auto type = part->Attr("type");
          if (!type.empty() && type != "conn" && PresetShape(type)) {
            style.shape = type;
            auto* owner = part->parent.get();
            while (owner && owner->Local() != "layoutNode") owner = owner->parent.get();
            style.style_layout = owner;
          }
        }
        if (tag == "layoutNode" || tag == "forEach" || tag == "if" || tag == "else")
          for (const auto& item : part->children) self(self, item.get(), sibling, active);
      };
      collect(collect, node, false, true);
      scope[depth] = style.children;
    }
  }
  if (org_algorithm || (horizontal && !connectors && Attr(each, "axis") == "ch" &&
      (nested_direction == "fromT" || nested_direction == "fromB"))) {
    std::vector<size_t> ancestors;
    std::vector<std::pair<int, int>> spans(rows.size());
    std::vector<std::optional<double>> gaps(rows.size());
    std::vector<double> above(rows.size());
    int leaves = 0, levels = 1;
    double max_above = 0;
    for (size_t i = 0; i < rows.size(); ++i) {
      const int depth = rows[i].second;
      while (!ancestors.empty() && rows[ancestors.back()].second >= depth) {
        auto previous = ancestors.back();
        spans[previous].second = leaves;
        if (rows[previous].second == depth) gaps[leaves - 1] = node_layouts[previous].after;
        ancestors.pop_back();
      }
      spans[i].first = leaves;
      ancestors.push_back(i);
      levels = std::max(levels, depth + 1);
      if (i + 1 == rows.size() || rows[i + 1].second <= depth) ++leaves;
    }
    for (auto i : ancestors) spans[i].second = leaves;
    if (org_algorithm) {
      std::string align;
      for (const auto& param : org_algorithm->children)
        if (param->Attr("type") == "hierAlign") align = param->Attr("val");
      org_sideways = align.starts_with('l') || align.starts_with('r');
      const bool sideways = org_sideways;
      const double breadth = sideways ? size.height() : size.width();
      const double depth_extent = sideways ? size.width() : size.height();
      const double slot = breadth / leaves, tier = depth_extent / levels;
      const double w = slot / (1 + spacing), h = tier / 1.5;
      for (size_t i = 0; i < rows.size(); ++i) {
        const auto [first, end] = spans[i];
        double cross = (first + end) * slot / 2 - w / 2;
        if (diagram_direction == "rev") cross = breadth - cross - w;
        double along = rows[i].second * tier + (tier - h) / 2;
        if (align.starts_with('b') || align.starts_with('r')) along = depth_extent - along - h;
        hierarchy.emplace_back(sideways ? along : cross, sideways ? cross : along,
                               sideways ? h : w, sideways ? w : h);
      }
    } else if (levels > 1) {
      double requested = 0, default_gaps = 0;
      for (int i = 0; i + 1 < leaves; ++i) {
        if (gaps[i]) requested += *gaps[i];
        else ++default_gaps;
      }
      const double scale = requested > size.width() / 2 ? size.width() / (2 * requested) : 1.;
      const double w = (size.width() - requested * scale) / (leaves + default_gaps * spacing);
      std::vector<double> x(leaves, 0.);
      for (int i = 1; i < leaves; ++i)
        x[i] = x[i-1] + w + (gaps[i-1] ? *gaps[i-1] * scale : spacing * w);
      ancestors.clear();
      const double default_gap = spacing * size.height() / (levels + spacing * (levels - 1));
      for (size_t i = 0; i < rows.size(); ++i) {
        const auto depth = rows[i].second;
        ancestors.resize(depth);
        if (depth) {
          const auto parent = ancestors.back();
          above[i] = above[parent] + node_layouts[parent].below.value_or(default_gap);
        }
        max_above = std::max(max_above, above[i]);
        ancestors.push_back(i);
      }
      const double vscale = max_above > size.height() / 2 ? size.height() / (2 * max_above) : 1.;
      const double h = (size.height() - max_above * vscale) / levels;
      for (size_t i = 0; i < rows.size(); ++i) {
        const auto [first, end] = spans[i];
        const double right = x[end-1] + w;
        const double top = rows[i].second * h + above[i] * vscale;
        hierarchy.emplace_back(reverse ? size.width() - right : x[first],
                               nested_direction == "fromB" ? size.height() - top - h : top, right - x[first], h);
      }
    }
  }
  // Linear algorithms assign a slot first. Child size constraints operate on
  // that allocation, including the measured span of a nested child list.
  auto constrain_slot = [&](size_t i, gfx::RectF slot, gfx::SizeF child_span) {
    auto* owner = node_layouts[i].style_layout ? node_layouts[i].style_layout : main_style;
    if (!owner) return slot;
    auto* point = rows[i].first->parent.get();
    auto apply = [&](Node* scope, const std::string& name) {
      auto* list = selected_child(selected_child, scope, "constrLst", point);
      if (!list) return;
      std::map<DiagramDimension, double> natural;
      bool limited = false;
      for (const auto& item : list->children) {
        auto target = item->Attr("forName"), dim = item->Attr("type");
        if (target != name || (dim != "w" && dim != "h") ||
            (item->Attr("op") != "gte" && item->Attr("op") != "lte")) continue;
        limited = true;
        natural[{target, dim}] = dim == "w" ? slot.width() : slot.height();
        auto reference = item->Attr("refForName");
        if (!reference.empty() && reference != target && !child_span.IsEmpty()) {
          natural[{reference, "w"}] = child_span.width();
          natural[{reference, "h"}] = child_span.height();
        }
      }
      if (!limited) return;
      auto dimensions = DiagramDimensions(list, slot.size(), natural);
      float w = slot.width(), h = slot.height();
      if (auto it = dimensions.find({name, "w"}); it != dimensions.end()) w = std::max(0., it->second);
      if (auto it = dimensions.find({name, "h"}); it != dimensions.end()) h = std::max(0., it->second);
      slot = gfx::RectF(slot.CenterPoint().x() - w/2, slot.CenterPoint().y() - h/2, w, h);
    };
    Node* group = owner->parent.get();
    while (group && group->Local() != "layoutNode") group = group->parent.get();
    if (group) apply(group, owner->Attr("name"));
    apply(owner, {});
    return slot;
  };
  if (linear && !hierarchy.empty()) {
    std::vector<gfx::RectF> descendants(rows.size());
    std::vector<size_t> ancestors;
    std::vector<size_t> parents(rows.size(), rows.size());
    for (size_t i = 0; i < rows.size(); ++i) {
      ancestors.resize(rows[i].second);
      if (!ancestors.empty()) parents[i] = ancestors.back();
      ancestors.push_back(i);
    }
    for (size_t i = rows.size(); i-- > 0;) {
      hierarchy[i] = constrain_slot(i, hierarchy[i], descendants[i].size());
      if (parents[i] != rows.size()) {
        descendants[parents[i]].Union(hierarchy[i]);
        descendants[parents[i]].Union(descendants[i]);
      }
    }
  }
  auto labels = [&](Node* part) {
    std::map<std::string, Node*> result;
    if (part) for (const auto& item : part->children)
      if (item->uri == data->uri && item->Local() == "styleLbl") result.emplace(item->Attr("name"), item.get());
    return result;
  };
  auto quick_labels = labels(quick_style), color_labels = labels(colors);
  struct DiagramStyle { std::string label; unsigned index = 0; unsigned count = 1; };
  std::map<std::pair<std::string, std::string>, Node*> presentations;
  for (const auto& point : points->children) {
    auto* properties = child(point.get(), "prSet");
    if (point->Attr("type") == "pres" && properties)
      presentations.emplace(std::pair{properties->Attr("presAssocID"), properties->Attr("presName")}, point.get());
  }
  auto style_for = [&](Node* layout_node, const std::string& id, size_t ordinal, size_t count) {
    DiagramStyle style{Attr(layout_node, "styleLbl"), static_cast<unsigned>(ordinal), static_cast<unsigned>(count)};
    auto it = presentations.find({id, Attr(layout_node, "name")});
    if (it != presentations.end()) {
      auto* props = child(it->second, "prSet");
      const auto label = props->Attr("presStyleLbl");
      if (!label.empty()) style.label = label;
      unsigned n;
      if (base::StringToUint(props->Attr("presStyleIdx"), &n)) style.index = n;
      if (base::StringToUint(props->Attr("presStyleCnt"), &n) && n) style.count = n;
    }
    return style;
  };
  const auto drawing_uri = rows.front().first->First(A, "p")->uri;
  auto drawing_child = [&](Node* parent, const char* name) {
    auto* node = parent->Add(name);
    node->name = std::string("a:") + name;
    node->uri = drawing_uri;
    return node;
  };
  std::map<Node*, std::vector<Node*>> palettes;
  for (const auto& [name, label] : color_labels) {
    for (const auto& list : label->children) {
      for (const auto& entry : list->children)
        if (Namespace(entry->uri) == A && entry->Local() != "extLst") palettes[list.get()].push_back(entry.get());
    }
  }
  auto geometry = [&](double x, double y, double width, double height, const std::string& type,
                      const DiagramStyle& selection, double rotation = 0.) {
    auto* shape = tree->Add("sp");
    auto* props = shape->Add("spPr");
    auto* transform = drawing_child(props, "xfrm");
    if (rotation) transform->SetAttr("rot", base::NumberToString(base::ClampRound(rotation * 60000)));
    auto* offset = transform->Add("off");
    offset->SetAttr("x", base::NumberToString(base::ClampRound(x * 9525)));
    offset->SetAttr("y", base::NumberToString(base::ClampRound(y * 9525)));
    auto* extent = transform->Add("ext");
    const int minimum = type == "line" ? 0 : 1;
    extent->SetAttr("cx", base::NumberToString(std::max(minimum, base::ClampRound(width * 9525))));
    extent->SetAttr("cy", base::NumberToString(std::max(minimum, base::ClampRound(height * 9525))));
    if (!type.empty()) drawing_child(props, "prstGeom")->SetAttr("prst", type);
    auto quick = quick_labels.find(selection.label);
    auto color = color_labels.find(selection.label);
    auto* refs = quick == quick_labels.end() ? nullptr : child(quick->second, "style");
    if (refs || color != color_labels.end()) {
      auto* style = shape->Add("style");
      for (auto [ref_name, list_name] : {std::pair{"lnRef", "linClrLst"}, {"fillRef", "fillClrLst"},
          {"effectRef", "effectClrLst"}, {"fontRef", "txFillClrLst"}}) {
        auto* source = First(refs, A, ref_name);
        auto* list = color == color_labels.end() ? nullptr : child(color->second, list_name);
        auto palette = palettes.find(list);
        if (!source && palette == palettes.end()) continue;
        auto* ref = source ? style->Insert(source->Clone()) : drawing_child(style, ref_name);
        if (!source) ref->SetAttr("idx", std::string_view(ref_name) == "fontRef" ? "minor" : "1");
        if (palette == palettes.end()) continue;
        const auto& stops = palette->second;
        const auto method = list->Attr("meth");
        double position = selection.index % stops.size();
        if (method.empty() || method == "span")
          position = selection.count > 1 ? std::min(1., double(selection.index) / (selection.count - 1)) * (stops.size() - 1) : 0.;
        const size_t index = static_cast<size_t>(position);
        const double fraction = position - index;
        ref->children.clear();
        if (fraction > 0. && index + 1 < stops.size()) {
          auto first = theme.Resolve(stops[index], true), last = theme.Resolve(stops[index + 1], true);
          if (first && last) {
            color_utils::HSL from, to;
            color_utils::SkColorToHSL(*first, &from);
            color_utils::SkColorToHSL(*last, &to);
            if (!from.s) from.h = to.h;
            if (!to.s) to.h = from.h;
            const double hue = from.h + fraction * std::fmod(to.h - from.h + 1., 1.);
            const auto rgb = color_utils::HSLToSkColor({hue - std::floor(hue),
                std::lerp(from.s, to.s, fraction), std::lerp(from.l, to.l, fraction)}, 255);
            auto* mixed = drawing_child(ref, "srgbClr");
            mixed->SetAttr("val", base::StringPrintf("%06X", rgb & 0xffffff));
            const auto alpha = base::ClampRound(std::lerp(double(SkColorGetA(*first)), double(SkColorGetA(*last)), fraction) * 100000 / 255);
            if (alpha < 100000) drawing_child(mixed, "alpha")->SetAttr("val", base::NumberToString(alpha));
            continue;
          }
        }
        ref->Insert(stops[index]->Clone());
      }
    } else if (!type.empty()) {
      drawing_child(props, "noFill");
      drawing_child(props, "ln")->Add("solidFill")->Add("schemeClr")->SetAttr("val", "accent1");
    }
    return shape;
  };
  struct DiagramFontTarget { Node* body; Node* layout_node; Node* point; };
  std::vector<DiagramFontTarget> font_targets;
  auto apply_font_constraints = [&] {
    // Evaluate only the layout branches used to generate these shapes. Group
    // repeated instances by the active constraint list and presentation name.
    constexpr std::array<std::string_view, 2> dimensions{"primFontSz", "secFontSz"};
    using FontKey = DiagramDimension;
    struct Scope {
      std::map<FontKey, double> natural;
      std::map<std::string, std::vector<size_t>> targets;
    };
    std::map<Node*, Scope> scopes;
    std::map<Node*, bool> has_rules;
    for (size_t i = 0; i < font_targets.size(); ++i) {
      const auto& target = font_targets[i];
      std::array<int, 2> natural{};
      for (auto* paragraph : target.body->All(A, "p")) {
        auto& natural_size = natural[Units(Attr(First(paragraph, A, "pPr"), "lvl"), 1, 0, 0, 8) != 0];
        for (const auto& run : paragraph->children) {
          Node* props = run->Is(A, "pPr") ? run->First(A, "defRPr") : run->First(A, "rPr");
          natural_size = std::max(natural_size, Units(Attr(props, "sz"), 1, 0, 0, 400000));
        }
      }
      for (auto* owner = target.layout_node; owner; owner = owner->parent.get()) {
        if (owner->Local() != "layoutNode") continue;
        auto* list = selected_child(selected_child, owner, "constrLst", target.point);
        if (!list) continue;
        auto [it, added] = has_rules.try_emplace(list);
        if (added) it->second = std::ranges::any_of(list->children, [](const auto& c) {
          return c->Local() == "constr" && (c->Attr("type") == "primFontSz" || c->Attr("type") == "secFontSz");
        });
        if (!it->second) continue;
        auto& scope = scopes[list];
        const auto name = owner == target.layout_node ? std::string() : target.layout_node->Attr("name");
        scope.targets[name].push_back(i);
        for (size_t k = 0; k < dimensions.size(); ++k) if (natural[k]) {
          auto [natural_size, fresh] = scope.natural.emplace(FontKey{name, std::string(dimensions[k])}, natural[k]);
          if (!fresh) natural_size->second = std::min(natural_size->second, double(natural[k]));
        }
      }
    }
    std::map<std::pair<size_t, size_t>, int> limits;
    // A parent can constrain a named child's secondary font, while the
    // child uses that font as the source for its own primary font.
    std::vector<std::vector<std::pair<Node*, std::string>>> uses(font_targets.size());
    std::set<Node*> pending;
    for (const auto& [list, scope] : scopes) {
      pending.insert(list);
      for (const auto& [name, group] : scope.targets)
        for (size_t i : group) uses[i].emplace_back(list, name);
    }
    for (unsigned pass = 0; !pending.empty() && pass < 64; ++pass) {
      std::set<Node*> changed;
      for (auto* list : pending) {
        auto& scope = scopes.at(list);
        auto sizes = DiagramDimensions(list, {}, scope.natural, true);
        for (const auto& [name, group] : scope.targets) for (size_t k = 0; k < dimensions.size(); ++k) {
          const std::string dimension(dimensions[k]);
          auto found = sizes.find({name, dimension});
          if (found == sizes.end() || found->second <= 0) continue;
          int limit = std::clamp(base::ClampRound(found->second), 100, 400000);
          for (size_t i : group) {
            auto [it, added] = limits.emplace(std::pair(i, k), limit);
            if (!added && it->second <= limit) continue;
            it->second = limit;
            for (const auto& [other, alias] : uses[i]) {
              if (other == list) continue;
              auto [cap, fresh] = scopes.at(other).natural.emplace(FontKey{alias, dimension}, limit);
              if (!fresh && cap->second <= limit) continue;
              cap->second = limit;
              changed.insert(other);
            }
          }
        }
      }
      pending.swap(changed);
    }
    for (const auto& [target, limit] : limits) for (auto* paragraph : font_targets[target.first].body->All(A, "p")) {
      auto* props = paragraph->First(A, "pPr");
      if ((Units(Attr(props, "lvl"), 1, 0, 0, 8) != 0) != (target.second != 0)) continue;
      if (!props) props = paragraph->Add("pPr", paragraph->children.empty() ? nullptr : paragraph->children.front().get());
      auto constrain = [&](Node* format) {
        format->SetAttr("sz", base::NumberToString(std::min(limit, Units(Attr(format, "sz"), 1, limit, 100, 400000))));
      };
      auto* defaults = props->First(A, "defRPr");
      constrain(defaults ? defaults : props->Add("defRPr", props->First(A, "extLst")));
      for (const auto& run : paragraph->children) {
        if (auto* format = run->First(A, "rPr")) constrain(format);
        if (run->Is(A, "endParaRPr")) constrain(run.get());
      }
    }
  };
  const bool root_composite = Attr(algorithm, "type") == "composite";
  const bool child_composite = linear && Attr(nested_alg, "type") == "composite" && Attr(each, "axis") == "ch";
  auto render_composite = [&] {
    Node* group_layout = root_composite ? layout : nested_layout;
    std::vector<std::pair<size_t, size_t>> groups;
    if (root_composite) groups.emplace_back(0, rows.size());
    else for (size_t begin = 0; begin < rows.size();) {
      size_t end = begin + 1;
      while (end < rows.size() && rows[end].second > rows[begin].second) ++end;
      groups.emplace_back(begin, end);
      begin = end;
    }
    const double slot = length / (groups.size() + spacing * (groups.size() - 1));
    struct Part { gfx::RectF bounds; std::string preset; double rotation; std::vector<Node*> bodies; DiagramStyle style; Node* layout_node; };
    std::vector<Part> parts;
    // A presentation point can carry its own rotation and map several semantic
    // points to a single displayed text body through presOf connections.
    std::map<std::string, std::vector<std::pair<int, Node*>>> associations;
    std::map<std::string, std::string> transitions;
    if (auto* connections = child(data, "cxnLst")) for (const auto& edge : connections->children) {
      const auto src = edge->Attr("srcId"), dst = edge->Attr("destId"), type = edge->Attr("type");
      if ((type.empty() || type == "parOf") && !edge->Attr("sibTransId").empty()) transitions[dst] = edge->Attr("sibTransId");
      if (type == "presOf" && nodes.contains(src)) {
        int order = 0;
        base::StringToInt(edge->Attr("destOrd"), &order);
        if (auto* body = child(nodes.at(src), "t")) associations[dst].emplace_back(order, body);
      }
    }
    for (auto& [id, entries] : associations) std::stable_sort(entries.begin(), entries.end(),
        [](const auto& a, const auto& b) { return a.first < b.first; });
    for (size_t n = 0; n < groups.size(); ++n) {
      auto [begin, end] = groups[n];
      Node* context = root_composite ? root_point : rows[begin].first->parent.get();
      const gfx::SizeF area = root_composite ? size : gfx::SizeF(horizontal ? slot : size.width(), horizontal ? size.height() : slot);
      const double origin = root_composite ? 0. : (reverse ? groups.size() - n - 1 : n) * slot * (1 + spacing);
      auto rects = CompositeBounds(selected_child(selected_child, group_layout, "constrLst", context), area);
      if (rects.empty()) return false;
      std::set<Node*> placed;
      auto collect = [&](auto& self, Node* container, bool transition) -> void {
        if (!container) return;
        for (const auto& item : container->children) {
          if (item->uri != data->uri) continue;
          const auto tag = item->Local();
          if (tag == "choose") { self(self, choose(item.get(), context), transition); continue; }
          if (tag == "forEach" && item->Attr("axis") == "followSib" && item->Attr("ptType") == "sibTrans") {
            if (n + 1 < groups.size() || item->Attr("hideLastTrans") == "0") self(self, item.get(), true);
            continue;
          }
          if (tag != "layoutNode") continue;
          const auto name = item->Attr("name");
          auto rect = rects.find(name);
          auto* shape = selected_child(selected_child, item.get(), "shape", context);
          auto type = Attr(shape, "type");
          if (!shape || rect == rects.end() || Attr(selected_child(selected_child, item.get(), "alg", context), "type") == "sp") continue;
          if (!type.empty() && !PresetShape(type)) continue;
          auto& part = parts.emplace_back(Part{rect->second, type, ParseSheetNumber(shape->Attr("rot")).value_or(0.), {}, {}, item.get()});
          part.bounds.Offset(horizontal ? origin : 0., horizontal ? 0. : origin);
          auto id = context->Attr("modelId");
          if (transition && transitions.contains(id)) id = transitions.at(id);
          part.style = style_for(item.get(), id, n, groups.size());
          auto presentation = presentations.find({id, name});
          if (presentation != presentations.end()) {
            auto* props = child(presentation->second, "prSet");
            if (auto angle = ParseSheetNumber(Attr(props, "custAng"))) part.rotation += *angle / 60000.;
            auto bodies = associations.find(presentation->second->Attr("modelId"));
            if (bodies != associations.end()) for (const auto& entry : bodies->second) part.bodies.push_back(entry.second);
          }
          auto* select = child(item.get(), "presOf");
          if (part.bodies.empty() && !transition && select) {
            const auto axis = select->Attr("axis");
            if (axis == "self") { if (auto* body = child(context, "t")) part.bodies.push_back(body); }
            if (axis == "ch" || axis == "des") for (size_t j = begin; j < end; ++j) {
              if (!root_composite && j == begin) continue;
              auto parent = parent_of.find(rows[j].first->parent->Attr("modelId"));
              if (axis == "des" || (parent != parent_of.end() && parent->second == id)) part.bodies.push_back(rows[j].first);
            }
          }
          placed.insert(part.bodies.begin(), part.bodies.end());
        }
      };
      collect(collect, group_layout, false);
      for (size_t j = begin; j < end; ++j) if (!placed.contains(rows[j].first)) return false;
      if (parts.size() > kMaxDocumentBlocks - model.diagram_nodes) return false;
    }
    for (auto& part : parts) {
      auto* shape = geometry(part.bounds.x(), part.bounds.y(), part.bounds.width(), part.bounds.height(), part.preset, part.style, part.rotation);
      if (part.bodies.empty()) continue;
      shape->SetAttr("modelId", part.bodies.front()->parent->Attr("modelId"));
      auto body = part.bodies.front()->Clone();
      body->uri = kDiagramShape;
      body->name = "dsp:txBody";
      for (size_t j = 1; j < part.bodies.size(); ++j)
        for (auto* paragraph : part.bodies[j]->All(A, "p")) body->Insert(paragraph->Clone());
      font_targets.push_back({body.get(), part.layout_node, part.bodies.front()->parent.get()});
      shape->Insert(std::move(body));
    }
    return !parts.empty();
  };
  if (!org_algorithm && (root_composite || child_composite) && render_composite()) {
    apply_font_constraints();
    auto* result = tree.get();
    model.diagram_shapes.push_back(std::move(tree));
    return result;
  }
  if (org_algorithm) {
    // A shared bus in the gap between tiers keeps connectors out of adjacent
    // boxes, including parents that have many children with uneven subtrees.
    std::vector<size_t> ancestors;
    std::map<size_t, std::vector<size_t>> reports;
    for (size_t i = 0; i < rows.size(); ++i) {
      ancestors.resize(rows[i].second);
      if (!ancestors.empty()) reports[ancestors.back()].push_back(i);
      ancestors.push_back(i);
    }
    for (const auto& [parent_index, direct] : reports) {
      const auto& box = hierarchy[parent_index];
      const auto& first = hierarchy[direct.front()];
      const bool sideways = org_sideways;
      const bool forward = sideways ? first.x() > box.x() : first.y() > box.y();
      const double from = sideways ? (forward ? box.right() : box.x()) : (forward ? box.bottom() : box.y());
      const double to = sideways ? (forward ? first.x() : first.right()) : (forward ? first.y() : first.bottom());
      const double bus = (from + to) / 2;
      const auto style = style_for(connector_style, {}, parent_index, rows.size());
      auto segment = [&](double across1, double depth1, double across2, double depth2) {
        if (across1 == across2 && depth1 == depth2) return;
        const double cross = std::min(across1, across2), depth = std::min(depth1, depth2);
        const double breadth = std::abs(across1 - across2), length = std::abs(depth1 - depth2);
        geometry(sideways ? depth : cross, sideways ? cross : depth, sideways ? length : breadth,
                 sideways ? breadth : length, "line", style);
      };
      const double center = sideways ? box.CenterPoint().y() : box.CenterPoint().x();
      double minimum = center, maximum = center;
      segment(center, from, center, bus);
      for (auto i : direct) {
        const auto point = hierarchy[i].CenterPoint();
        const double cross = sideways ? point.y() : point.x();
        minimum = std::min(minimum, cross);
        maximum = std::max(maximum, cross);
        segment(cross, bus, cross, to);
      }
      segment(minimum, bus, maximum, bus);
    }
  }
  auto connect_nodes = [&](size_t first, size_t count, bool closed) {
    if (!connectors || count < 2) return;
    const double w = hierarchy[first].width(), h = hierarchy[first].height();
    if (w <= 0 || h <= 0) return;
    for (size_t n = 0; n < count - !closed; ++n) {
      const auto a = hierarchy[first+n].CenterPoint(), b = hierarchy[first+(n+1)%count].CenterPoint();
      const double dx = b.x()-a.x(), dy = b.y()-a.y(), distance = std::hypot(dx, dy);
      if (!distance) continue;
      const double covered = 1. / std::max(std::abs(dx)/w, std::abs(dy)/h);
      if (covered >= 1.) continue;
      const double width = distance * (1.-covered), height = std::min({w/4, h/4, width/2});
      geometry((a.x()+b.x()-width)/2, (a.y()+b.y()-height)/2, width, height, "rightArrow",
               style_for(connector_style, {}, n, count), std::atan2(dy, dx) * 180. / std::numbers::pi);
    }
  };
  if (snake) {
    bool by_column = false, alternating = false, center = false;
    std::string corner, breakpoint;
    int fixed_count = 2;
    double aspect = 1.;
    for (const auto& param : algorithm->children) {
      if (param->Local() != "param") continue;
      const auto type = param->Attr("type"), value = param->Attr("val");
      if (type == "flowDir") by_column = value == "col";
      else if (type == "contDir") alternating = value == "revDir";
      else if (type == "grDir") corner = value;
      else if (type == "bkpt") breakpoint = value;
      else if (type == "off") center = value == "ctr";
      else if (type == "bkPtFixedVal") {
        int count;
        if (base::StringToInt(value, &count) && count > 0 && count <= 32766) fixed_count = count;
      } else if (type == "ar") {
        if (auto ratio = ParseSheetNumber(value); ratio && *ratio > 0) aspect = *ratio;
      }
    }
    const int count = static_cast<int>(rows.size());
    auto grid = [&](int capacity) {
      const int lines = (count + capacity - 1) / capacity;
      return by_column ? std::pair{lines, capacity} : std::pair{capacity, lines};
    };
    auto cell_size = [&](int columns, int grid_rows) {
      return gfx::SizeF(size.width() / (columns + spacing * (columns - 1)),
                        size.height() / (grid_rows + spacing * (grid_rows - 1)));
    };
    int capacity = std::min(count, fixed_count);
    if (breakpoint == "bal") capacity = base::ClampCeil(std::sqrt(count));
    else if (breakpoint != "fixed") {
      // Maximize the size that fits at the requested aspect ratio. All capacities
      // yielding the same line count fit no better than the smallest of them.
      double largest = -1.;
      for (int n = 1; n <= count;) {
        auto [columns, grid_rows] = grid(n);
        const auto cell = cell_size(columns, grid_rows);
        const double height = std::min(double(cell.height()), cell.width() / aspect);
        if (height > largest) { capacity = n; largest = height; }
        const int lines = (count + n - 1) / n;
        if (lines == 1) break;
        n = (count - 1) / (lines - 1) + 1;
      }
    }
    auto [cols, grid_rows] = grid(capacity);
    const auto cell = cell_size(cols, grid_rows);
    const double w = cell.width(), h = cell.height();
    for (int i = 0; i < count; ++i) {
      const int line = i / capacity, used = std::min(capacity, count - line * capacity);
      double slot = i % capacity + (center ? (capacity - used) / 2. : 0.);
      if (alternating && line % 2) slot = capacity - 1 - slot;
      double col = by_column ? line : slot, row = by_column ? slot : line;
      if (corner == "tR" || corner == "bR") col = cols - 1 - col;
      if (corner == "bL" || corner == "bR") row = grid_rows - 1 - row;
      hierarchy.emplace_back(col * w * (1 + spacing), row * h * (1 + spacing), w, h);
    }
    connect_nodes(0, rows.size(), false);
  }
  if (cycle) {
    double start = 0, sweep = 360;
    bool center_first = false;
    for (const auto& param : algorithm->children) {
      if (param->Local() != "param") continue;
      const auto type = param->Attr("type"), value = param->Attr("val");
      if (type == "stAng") start = std::fmod(ParseSheetNumber(value).value_or(0.), 360.);
      if (type == "spanAng") sweep = std::clamp(ParseSheetNumber(value).value_or(360.), -360., 360.);
      if (type == "ctrShpMap") center_first = value == "fNode";
    }
    const size_t first = center_first ? 1 : 0, count = rows.size() - first;
    const bool closed = std::abs(sweep) == 360.;
    const double angle_step = sweep / std::max<size_t>(1, closed ? count : count ? count-1 : 0);
    constexpr double radians = std::numbers::pi / 180.;
    const double chord = count > 1 ? std::sin(std::min(180., std::abs(angle_step)) * radians / 2) : 1.;
    // Adjacent rectangle diagonals must fit in the chord between their centers.
    const double fraction = std::max(.00001, chord / (std::sqrt(2.) * (1. + spacing) + chord));
    const double w = size.width() * fraction, h = size.height() * fraction;
    for (size_t i = 0; i < rows.size(); ++i) {
      double x = size.width()/2., y = size.height()/2.;
      if (i >= first && (center_first || count > 1)) {
        const double angle = (start + (i-first) * angle_step) * radians;
        x += (size.width()-w) / 2 * std::sin(angle);
        y -= (size.height()-h) / 2 * std::cos(angle);
      }
      hierarchy.emplace_back(x-w/2, y-h/2, w, h);
    }
    auto* hide = child(child(layout, "varLst"), "hideLastTrans");
    const bool close_link = closed && !(hide && Flag(hide, "val"));
    connect_nodes(first, count, close_link);
  }
  for (size_t i = 0; i < rows.size(); ++i) {
    auto [source, depth] = rows[i];
    const double pos = (reverse ? rows.size() - i - 1 : i) * (step + gap);
    const double left = linear ? 0. : std::min(size.width() * .6, depth * std::min(22., size.width() * .08));
    auto bounds = hierarchy.empty() ? gfx::RectF(horizontal ? pos : left, horizontal ? 0. : pos,
        horizontal ? step : size.width() - left, horizontal ? size.height() : step) : hierarchy[i];
    if (linear && hierarchy.empty()) bounds = constrain_slot(i, bounds, {});
    const auto& shape_type = node_layouts[i].shape.empty() ? preset : node_layouts[i].shape;
    auto* shape = geometry(bounds.x(), bounds.y(), bounds.width(), bounds.height(),
                           linear || cycle || snake || org_algorithm ? (shape_type.empty() ? "rect" : shape_type) : "",
                           style_for(node_layouts[i].style_layout ? node_layouts[i].style_layout : main_style,
                                     source->parent->Attr("modelId"), i, rows.size()));
    shape->SetAttr("modelId", source->parent->Attr("modelId"));
    bool connected = false;
    if (connectors && i + 1 < rows.size()) {
      const auto id = source->parent->Attr("modelId");
      const auto next = rows[i + 1].first->parent->Attr("modelId");
      const auto parent = parent_of.find(id), next_parent = parent_of.find(next);
      connected = next_parent != parent_of.end() &&
          (next_parent->second == id || (parent != parent_of.end() && next_parent->second == parent->second));
    }
    if (connected && gap > 0) {
      const double start = reverse ? pos - gap : pos + step;
      const double width = std::min(gap, (horizontal ? size.height() : size.width()) / 4.);
      geometry(horizontal ? start : (size.width() - width) / 2.,
               horizontal ? (size.height() - width) / 2. : start,
               horizontal ? gap : width, horizontal ? width : gap,
               horizontal ? (reverse ? "leftArrow" : "rightArrow") : (reverse ? "upArrow" : "downArrow"),
               style_for(connector_style, {}, i, rows.size()));
    }
    auto body = source->Clone();
    body->uri = kDiagramShape;
    body->name = "dsp:txBody";
    auto* owner = node_layouts[i].style_layout ? node_layouts[i].style_layout : main_style;
    if (owner) font_targets.push_back({body.get(), owner, source->parent.get()});
    shape->Insert(std::move(body));
  }
  apply_font_constraints();
  auto* result = tree.get();
  model.diagram_shapes.push_back(std::move(tree));
  return result;
}

Node* DiagramTree(Model& model, const Relationships& links, Node* ids, gfx::SizeF size, const SlideColors& theme, DiagramBindings* bindings = nullptr) {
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
      // A page-scoped edit must not recolor another frame sharing either part.
      auto claim_part = [&](const std::string& part) {
        auto [entry, fresh] = model.diagram_fill_parts.try_emplace(part);
        if (!fresh) {
          for (int id : entry->second) {
            model.doc->shape_fills.erase(id);
            model.fill_bindings.erase(id);
            model.diagram_fill_points.erase(id);
          }
          entry->second.clear();
        }
        return fresh;
      };
      const bool own_data = claim_part(data->second.target);
      const bool own_drawing = claim_part(drawing->second.target);
      if (bindings) {
        bindings->writable_fills &= own_data && own_drawing;
        bindings->data_path = data->second.target;
        bindings->drawing_path = drawing->second.target;
        std::map<std::string, Node*> points;
        std::map<std::string, std::vector<std::string>> presentations;
        for (const auto& collection : root->children) {
          if (collection->uri != root->uri) continue;
          for (const auto& item : collection->children) {
            if (item->uri != root->uri) continue;
            if (collection->Local() == "ptLst" && item->Local() == "pt") {
              const auto id = item->Attr("modelId");
              if (!id.empty()) {
                auto [entry, unique] = bindings->shape_points.emplace(id, item.get());
                if (!unique) entry->second = nullptr;
              }
              for (const auto& child : item->children)
                if (child->uri == root->uri && child->Local() == "t")
                  points.emplace(item->Attr("modelId"), child.get());
            } else if (collection->Local() == "cxnLst" && item->Local() == "cxn" && item->Attr("type") == "presOf") {
              presentations[item->Attr("srcId")].push_back(item->Attr("destId"));
            }
          }
        }
        if (bindings->writable_fills) {
          std::set<std::string> ids_seen;
          auto inspect = [&](auto& self, Node* group) -> void {
            for (const auto& member : group->children) {
              if (member->uri != kDiagramShape) continue;
              if (member->Local() == "grpSp") self(self, member.get());
              if (member->Local() != "sp") continue;
              auto id = member->Attr("modelId");
              if (!ids_seen.insert(id).second) bindings->shape_points.erase(id);
            }
          };
          inspect(inspect, tree);
        }
        for (const auto& [id, views] : presentations) {
          auto point = points.find(id);
          if (point != points.end() && views.size() == 1)
            bindings->bodies.emplace(views.front(), point->second);
        }
      }
      return tree;
    }
  }
  auto part = [&](const char* attribute, const char* role, const char* tag) -> Node* {
    auto link = links.find(ids->Attr(attribute, Ns::kOfficeRel));
    if (link == links.end() || !link->second.Is(role)) return nullptr;
    auto* node = model.package->Part(link->second.target);
    return node && node->uri == ids->uri && node->Local() == tag ? node : nullptr;
  };
  return LayoutDiagramData(model, root, part("lo", "diagramLayout", "layoutDef"),
                           part("cs", "diagramColors", "colorsDef"), part("qs", "diagramQuickStyle", "styleDef"), theme, size);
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
                                      const SlideAdjustments& adjustments = {}) {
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
      if (!adjustments.empty() && list->Is(A, "avLst")) {
        auto changed = adjustments.find(gd->Attr("name"));
        if (changed != adjustments.end()) {
          guides[changed->first] = changed->second;
          continue;
        }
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
  auto* preset = First(props, A, "prstGeom");
  const auto kind = PresetShape(!preset && target.shape->Is(P, "pic") ? "rect" : Attr(preset, "prst"));
  using Kind = SlideGeometry::Kind;
  float head_ratio = .5f;
  std::shared_ptr<Node> geometry;
  if (custom) {
    if (!First(custom, A, "cxnLst")) return {};
    geometry = custom->Clone(false);
    for (auto tag : {"avLst", "gdLst", "cxnLst"})
      if (auto* list = First(custom, A, tag)) geometry->Insert(list->Clone());
  } else {
    if (!kind) return {};
    switch (*kind) {
      case Kind::kRightArrow: case Kind::kLeftArrow: case Kind::kUpArrow: case Kind::kDownArrow: case Kind::kLeftRightArrow: {
        SlideGeometry shape{};
        shape.kind = *kind;
        ApplyPresetAdjustments(preset, shape);
        head_ratio = shape.head_adjustment;
        break;
      }
      case Kind::kPredefinedProcess: case Kind::kTerminator: case Kind::kFlowDocument: case Kind::kInputOutput:
      case Kind::kRectangle: case Kind::kRoundedRectangle: case Kind::kEllipse: case Kind::kDiamond: break;
      default: return {};
    }
  }
  gfx::Transform orientation;
  Orient(orientation, xfrm);
  return [rect = *rect, parent = target.parent, original = target.size, orientation, geometry, kind, head_ratio]
      (unsigned index, gfx::Size fitted, const SlideAdjustments& adjustment) -> std::optional<gfx::PointF> {
    if (fitted.IsEmpty()) fitted = original;
    const gfx::SizeF size(rect.width() * fitted.width() / original.width(), rect.height() * fitted.height() / original.height());
    const float w = size.width(), h = size.height();
    gfx::PointF site;
    if (geometry) {
      auto entries = geometry->First(A, "cxnLst")->All(A, "cxn");
      if (index >= entries.size()) return {};
      auto guides = ReadGuides(geometry.get(), size, adjustment);
      if (!guides) return {};
      auto* pos = First(entries[index], A, "pos");
      double x = GuideValue(*guides, Attr(pos, "x")), y = GuideValue(*guides, Attr(pos, "y"));
      if (!std::isfinite(x) || !std::isfinite(y)) return {};
      site = gfx::PointF(x / 9525., y / 9525.);
    } else if (*kind == Kind::kEllipse) {
      if (index >= 8) return {};
      const double angle = index * std::numbers::pi / 4.;
      site = gfx::PointF(w * .5f * (1 - std::sin(angle)), h * .5f * (1 - std::cos(angle)));
    } else if (*kind == Kind::kInputOutput) {
      const std::array<gfx::PointF, 6> sites = {{{3*w/5, 0}, {w/2, 0}, {w/10, h/2},
                                                 {2*w/5, h}, {w/2, h}, {9*w/10, h/2}}};
      if (index >= sites.size()) return {};
      site = sites[index];
    } else if (*kind == Kind::kLeftRightArrow) {
      const float head = std::clamp(std::min(w, h) * head_ratio, 0.f, w / 2);
      const std::array<gfx::PointF, 6> sites = {{{w, h/2}, {w-head, h}, {head, h}, {0, h/2}, {head, 0}, {w-head, 0}}};
      if (index >= sites.size()) return {};
      site = sites[index];
    } else {
      float x = w/2, y = h/2;
      const float head = std::max(0.f, std::min(w, h) * head_ratio);
      if (*kind == Kind::kRightArrow) x = w - std::min(w, head);
      if (*kind == Kind::kLeftArrow) x = std::min(w, head);
      if (*kind == Kind::kUpArrow) y = std::min(h, head);
      if (*kind == Kind::kDownArrow) y = h - std::min(h, head);
      const std::array<gfx::PointF, 4> sites = {{{x, 0}, {0, y}, {x, *kind == Kind::kFlowDocument ? h*20172/21600 : h}, {w, y}}};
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
    const auto fill = item->Attr("fill");
    const float shade = fill == "lighten" ? .4f : fill == "lightenLess" ? .2f :
                        fill == "darken" ? -.4f : fill == "darkenLess" ? -.2f : 0;
    result.push_back({std::move(contour), fill != "none", stroke != "0" && stroke != "false", shade});
  }
  return result;
}

struct HandleAxis {
  std::string guide, minimum, maximum;
  bool angle;
};

struct AdjustmentHandle {
  std::string x, y;
  std::vector<HandleAxis> axes;

  gfx::PointF Position(const ShapeGuides& guides, gfx::SizeF size) const {
    return gfx::PointF(GuideValue(guides, x) / (size.width() * 9525.),
                       GuideValue(guides, y) / (size.height() * 9525.));
  }
};

std::optional<SlideGeometry::Handle> ReadAdjustmentHandles(Node* geometry, gfx::SizeF size, const ShapeGuides& guides) {
  auto* list = First(geometry, A, "ahLst");
  auto* adjustable = First(geometry, A, "avLst");
  if (!list || !adjustable || size.IsEmpty()) return {};
  std::set<std::string> names;
  for (auto* guide : adjustable->All(A, "gd")) names.insert(guide->Attr("name"));
  std::vector<AdjustmentHandle> handles;
  SlideGeometry::Handle result;
  for (const auto& node : list->children) {
    const bool polar = node->Is(A, "ahPolar");
    if (!polar && !node->Is(A, "ahXY")) continue;
    auto* pos = node->First(A, "pos");
    AdjustmentHandle handle{Attr(pos, "x"), Attr(pos, "y"), {}};
    for (std::string axis : {polar ? "R" : "X", polar ? "Ang" : "Y"}) {
      auto name = node->Attr("gdRef" + axis);
      if (!name.empty() && names.contains(name) && std::isfinite(GuideValue(guides, name)))
        handle.axes.push_back({name, node->Attr("min" + axis), node->Attr("max" + axis), axis == "Ang"});
    }
    auto point = handle.Position(guides, size);
    if (handle.axes.empty() || !std::isfinite(point.x()) || !std::isfinite(point.y())) continue;
    result.positions.push_back(point);
    handles.push_back(std::move(handle));
  }
  if (handles.empty()) return {};
  std::shared_ptr<Node> source = geometry->Clone();
  result.evaluate = [source, size, handles](const SlideAdjustments& changes) -> SlideGeometry::Handle::State {
    auto guides = ReadGuides(source.get(), size, changes);
    if (!guides) return {};
    std::vector<gfx::PointF> positions;
    for (const auto& handle : handles) positions.push_back(handle.Position(*guides, size));
    return {std::move(positions), ReadCustomPaths(source.get(), size, *guides)};
  };
  // Invert the actual position guides, including trigonometric and pinned
  // formulas. Polar handles need not be centred on the shape's midpoint.
  result.adjustment_at = [source, size, handles](size_t index, const SlideAdjustments& initial, gfx::PointF target) {
    auto changes = initial;
    const auto& handle = handles.at(index);
    auto guides = ReadGuides(source.get(), size, changes);
    if (!guides) return initial;
    auto distance = [&](const ShapeGuides& values) {
      auto point = handle.Position(values, size);
      return std::hypot(double(point.x() - target.x()) * size.width(), double(point.y() - target.y()) * size.height());
    };
    double error = distance(*guides);
    auto best_changes = initial;
    double best_distance = error;
    int polar_seed = 0;
    for (int pass = 0; pass < 8 && error > .05; ++pass) {
      const double previous = error;
      for (const auto& axis : handle.axes) {
        const int start = base::ClampRound(GuideValue(*guides, axis.guide));
        const double lower = axis.minimum.empty() ? (axis.angle ? 0. : INT_MIN) : GuideValue(*guides, axis.minimum);
        const double upper = axis.maximum.empty() ? (axis.angle ? 21600000. : INT_MAX) : GuideValue(*guides, axis.maximum);
        if (!std::isfinite(lower) || !std::isfinite(upper)) continue;
        const int lo = base::ClampCeil(lower), hi = base::ClampFloor(upper);
        if (lo >= hi) continue;
        const bool was_changed = changes.contains(axis.guide);
        int best = start;
        std::optional<ShapeGuides> best_guides;
        auto probe = [&](double value) {
          const int n = std::clamp(base::ClampRound(value), lo, hi);
          changes[axis.guide] = n;
          auto values = ReadGuides(source.get(), size, changes);
          if (!values) return;
          const double d = distance(*values);
          if (d < error) { best = n; error = d; best_guides = std::move(values); }
        };
        const bool direct_x = handle.x == axis.guide, direct_y = handle.y == axis.guide;
        if (!axis.angle && (direct_x || direct_y)) {
          probe(handle.x == axis.guide ? target.x() * size.width() * 9525. : target.y() * size.height() * 9525.);
        }
        // Coarse samples cover angular wrap and wide or unspecified limits.
        const double span = double(hi) - lo;
        const bool independent = handle.axes.size() == 2 && direct_x && handle.y == handle.axes.back().guide &&
                                 handle.axes.front().guide == axis.guide;
        if (!independent)
          for (int k = 0; k <= 8 && error > .05; ++k) probe(lo + k * span / 8.);
        for (double step = independent ? 0 : span / 8.; step >= .5 && error > .05; step *= .5) {
          const int centre = best;
          probe(centre - step);
          probe(centre + step);
        }
        if (best != start && best_guides) {
          changes[axis.guide] = best;
          guides = std::move(best_guides);
        } else if (was_changed) changes[axis.guide] = start;
        else changes.erase(axis.guide);
      }
      if (error < best_distance) {
        best_distance = error;
        best_changes = changes;
      }
      if (previous - error >= .01) continue;
      // At zero radius every angle gives the same point. Start the next
      // radial search on a different ray; keep only an actual improvement.
      if (handle.axes.size() != 2 || !handle.axes.back().angle || polar_seed == 4) break;
      const auto& angle = handle.axes.back();
      const double lo = angle.minimum.empty() ? 0. : GuideValue(*guides, angle.minimum);
      const double hi = angle.maximum.empty() ? 21600000. : GuideValue(*guides, angle.maximum);
      if (!std::isfinite(lo) || !std::isfinite(hi) || hi <= lo) break;
      const auto previous_point = handle.Position(*guides, size);
      changes[angle.guide] = base::ClampRound(lo + (++polar_seed - .5) * (hi - lo) / 4.);
      guides = ReadGuides(source.get(), size, changes);
      if (!guides) break;
      const auto point = handle.Position(*guides, size);
      if (std::hypot((point.x() - previous_point.x()) * size.width(),
                     (point.y() - previous_point.y()) * size.height()) > .01) break;
      error = distance(*guides);
    }
    return best_changes;
  };
  return result;
}

Node* StyleMatrixEntry(Node* reference, const std::vector<Node*>& entries) {
  size_t index;
  return base::StringToSizeT(Attr(reference, "idx"), &index) && index && index <= entries.size()
      ? entries[index - 1] : nullptr;
}

Node* DrawingEffects(Node* properties, Node* reference, const SlideLayout& layout) {
  if (auto* effects = First(properties, A, "effectLst")) return effects;
  return First(StyleMatrixEntry(reference, layout.effect_styles), A, "effectLst");
}

bool Paragraphs(Model& model, Node* node, const std::string& path, const SlideLayout& inherited,
                SlideContent& content, gfx::Transform parent = {}, bool editable = true, GroupPaint group = {},
                Node* date_owner = nullptr);

void IndexDiagramMembers(Node* data, std::map<int, SlideContent::DiagramMember>& members) {
  auto child = [](Node* owner, std::string_view name) -> Node* {
    if (owner) for (auto& item : owner->children)
      if (item->uri == owner->uri && item->Local() == name) return item.get();
    return nullptr;
  };
  auto* points = child(data, "ptLst");
  if (!points) return;
  std::map<std::string, std::string> associations;
  std::map<std::string, std::vector<std::pair<unsigned, std::string>>> children;
  std::set<std::string> parents, visited;
  if (auto* links = child(data, "cxnLst")) for (const auto& edge : links->children) {
    const auto from = edge->Attr("srcId"), to = edge->Attr("destId"), type = edge->Attr("type");
    if (from.empty() || to.empty()) continue;
    if (type == "presOf") associations.try_emplace(to, from);
    if ((!type.empty() && type != "parOf") || !parents.insert(to).second) continue;
    unsigned ordinal = 0;
    base::StringToUint(edge->Attr("srcOrd"), &ordinal);
    children[from].emplace_back(ordinal, to);
  }
  for (auto& [id, list] : children) std::ranges::stable_sort(list);
  struct Visit { std::string id; int level, visible_depth, branch; };
  std::vector<Visit> pending;
  std::set<std::string> documents, visible;
  for (const auto& point : std::views::reverse(points->children)) {
    auto id = point->Attr("modelId"), type = point->Attr("type");
    auto association = Attr(child(point.get(), "prSet"), "presAssocID");
    if (type == "doc") documents.insert(id);
    if (!association.empty()) associations.try_emplace(id, association);
    if (!id.empty() && !parents.contains(id) && (type == "doc" || type.empty() || type == "node" || type == "asst"))
      pending.push_back({id, 0, 0, -1});
  }
  for (auto& [shape, member] : members) {
    const auto alias = associations.find(member.drawing);
    member.semantic = alias == associations.end() ? member.drawing : alias->second;
    if (!documents.contains(member.semantic)) visible.insert(member.semantic);
  }
  std::map<std::string, std::tuple<int, int, int>> order;
  int ordinal = 0;
  while (!pending.empty()) {
    auto [id, level, visible_depth, branch] = std::move(pending.back());
    pending.pop_back();
    if (!visited.insert(id).second) continue;
    if (visible.contains(id) && visible_depth++ < 2) branch = ordinal;
    order.emplace(id, std::tuple{ordinal++, level, branch});
    if (auto it = children.find(id); it != children.end())
      for (const auto& edge : std::views::reverse(it->second)) pending.push_back({edge.second, level + 1, visible_depth, branch});
  }
  for (auto& [shape, member] : members) {
    if (auto it = order.find(member.semantic); it != order.end())
      std::tie(member.order, member.level, member.branch) = it->second;
  }
}

bool ReadDiagramShapes(Model& model, Node* tree, const std::string& presentation_ns, const std::string& path,
                       const SlideLayout& inherited, SlideContent& content, const gfx::Transform& parent, GroupPaint group,
                       const DiagramBindings* bindings = nullptr, std::map<int, SlideContent::DiagramMember>* members = nullptr) {
  auto matrix = GroupTransform(First(DiagramChild(tree, "grpSpPr"), A, "xfrm"), parent);
  for (const auto& source : tree->children) {
    if (source->uri == kDiagramShape && source->Local() == "grpSp") {
      if (model.diagram_nodes >= kMaxDocumentBlocks) return true;
      ++model.diagram_nodes;
      if (!ReadDiagramShapes(model, source.get(), presentation_ns, path, inherited, content, matrix, group, bindings, members)) return false;
      continue;
    }
    if (source->uri != kDiagramShape || source->Local() != "sp") continue;
    auto shape = ProjectDiagram(model, source.get(), presentation_ns);
    if (!shape) return true;
    std::unique_ptr<Node> text_shape;
    auto* body = shape->First(P, "txBody");
    if (bindings && body) {
      const auto source_body = bindings->bodies.find(source->Attr("modelId"));
      auto* cached = DiagramChild(source.get(), "txBody");
      if (source_body != bindings->bodies.end() && cached) {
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
            auto visual = bind(bindings->drawing_path, drawing[i]);
            auto semantic = bind(bindings->data_path, data[i]);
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
      if (!Paragraphs(model, owner, path, inherited, content, matrix, false, group)) return false;
      auto it = content.shapes.find(owner);
      if (it == content.shapes.end()) return true;
      const int id = it->second;
      const auto model_id = source->Attr("modelId");
      if (members) (*members)[id].drawing = model_id;
      auto descriptor = model.doc->slide_shapes.find(id);
      if (descriptor == model.doc->slide_shapes.end()) return true;
      descriptor->second.smart_art = true;
      // The separately projected text box has no geometry of its own.
      const auto& geometry = descriptor->second.geometry;
      auto kind = PresetShape(geometry);
      if (!bindings || !bindings->writable_fills || model.doc->opening_viewport || !kind || *kind == SlideGeometry::Kind::kLine ||
          Flag(ShapeLocks(owner), "noSelect") || First(First(owner->First(P, "nvSpPr"), P, "cNvPr"), A, "hlinkClick")) return true;
      auto point = bindings->shape_points.find(model_id);
      auto* props = DiagramChild(source.get(), "spPr");
      if (point == bindings->shape_points.end() || !point->second || !props) return true;
      model.doc->shape_fills.try_emplace(id);
      model.diagram_fill_parts.at(bindings->drawing_path).push_back(id);
      model.diagram_fill_parts.at(bindings->data_path).push_back(id);
      if (model.saving) {
        model.fill_bindings.emplace(id, Binding{bindings->drawing_path, props});
        model.diagram_fill_points.emplace(id, Binding{bindings->data_path, point->second});
      }
      return true;
    };
    if (!project(std::move(shape)) || (text_shape && !project(std::move(text_shape)))) return false;
  }
  return true;
}

bool Paragraphs(Model& model, Node* node, const std::string& path, const SlideLayout& inherited,
                SlideContent& content, gfx::Transform parent, bool editable, GroupPaint group, Node* date_owner) {
  if (IsAlternate(*node)) {
    if (auto* branch = SelectBranch(*node, &*model.package, &content.links)) {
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
  bool title_placeholder = false;
  if (Namespace(node->uri) == P) {
    auto* ph = Placeholder(node);
    if (ph && content.fixed_objects) return true;
    if (ph && node->Is(P, "sp")) {
      auto found = inherited.placeholders.find(Key(ph, false));
      auto* layout_shape = found == inherited.placeholders.end() ? nullptr : found->second;
      auto type = ph->Attr("type");
      if (type.empty()) type = Attr(Placeholder(layout_shape), "type");
      title_placeholder = type == "title" || type == "ctrTitle";
      if ((type == "ftr" && !inherited.footer_placeholder_enabled) ||
          (type == "sldNum" && !inherited.number_placeholder_enabled)) return true;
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
  auto* frame_data = node->Is(P, "graphicFrame") ? First(node->First(A, "graphic"), A, "graphicData") : nullptr;
  if (node->Is(P, "sp") || node->Is(P, "cxnSp") || node->Is(P, "pic") ||
      (frame_data && (First(frame_data, A, "tbl") || ChartReference(frame_data)))) {
    auto* nv = node->First(P, node->Is(P, "sp") ? "nvSpPr" : node->Is(P, "pic") ? "nvPicPr" :
                        node->Is(P, "graphicFrame") ? "nvGraphicFramePr" : "nvCxnSpPr");
    auto* common = First(nv, P, "cNvPr");
    auto target = SlideLinkTarget(First(common, A, "hlinkClick"), content.links);
    auto hover = SlideLinkTarget(First(common, A, "hlinkHover"), content.links);
    if (hover.starts_with(kExternalLink)) hover.clear();
    if (!target.empty() || !hover.empty()) {
      if (auto rect = ShapePlacement(node, inherited)) {
        if (model.doc->slide_transforms.size() >= kMaxDocumentBlocks) return false;
        Block box;
        Place(model, content, node, *rect, parent, box);
        if (box.shape >= 0) {
          auto name = Attr(common, "descr");
          if (name.empty()) name = Attr(common, "name");
          model.doc->slide_actions[model.doc->sections.size() - 1].push_back(
              {box.shape, box.bounds.size(), std::move(target), base::UTF8ToUTF16(name),
               base::UTF8ToUTF16(Attr(First(common, A, "hlinkClick"), "tooltip")), std::move(hover)});
        }
      }
    }
  }
  if (node->Is(P, "graphicFrame")) {
    auto* data = frame_data;
    auto type = Attr(data, "uri");
    if (!content.fixed_objects && data && !ChartReference(data)) {
      if (auto placement = Bounds(node)) {
        if (model.doc->slide_transforms.size() >= kMaxDocumentBlocks) return false;
        Block frame;
        Place(model, content, node, *placement, parent, frame);
      }
    }
    if (data && (type == "http://schemas.openxmlformats.org/drawingml/2006/diagram" ||
                 type == "http://purl.oclc.org/ooxml/drawingml/diagram")) {
      auto placement = Bounds(node);
      if (!placement) return true;
      for (const auto& ids : data->children) {
        if (ids->uri != type || ids->Local() != "relIds") continue;
        DiagramBindings bindings;
        auto* frame_properties = node->First(P, "nvGraphicFramePr");
        auto* frame_locks = First(First(frame_properties, P, "cNvGraphicFramePr"), A, "graphicFrameLocks");
        bindings.writable_fills = !Flag(frame_locks, "noSelect") && !Flag(frame_locks, "noDrilldown") &&
            !First(First(frame_properties, P, "cNvPr"), A, "hlinkClick");
        auto* writable = editable && !content.fixed_objects && !model.package->signed_package ? &bindings : nullptr;
        auto* tree = DiagramTree(model, content.links, ids.get(), placement->size, content.colors, writable);
        if (!tree) continue;
        auto matrix = parent * placement->matrix;
        const auto frame = Attr(First(node->First(P, "nvGraphicFramePr"), P, "cNvPr"), "id");
        if (frame.empty() || content.fixed_objects) {
          if (!ReadDiagramShapes(model, tree, node->uri, path, inherited, content, matrix, group, writable)) return false;
          continue;
        }
        content.diagram_frames.emplace(frame, node);
        auto& members = content.diagrams[frame];
        if (!ReadDiagramShapes(model, tree, node->uri, path, inherited, content, matrix, group, writable, &members)) return false;
        auto data_link = content.links.find(ids->Attr("dm", Ns::kOfficeRel));
        auto* data_model = data_link == content.links.end() ? nullptr : model.package->Part(data_link->second.target);
        IndexDiagramMembers(data_model, members);
      }
      return true;
    }
    if (auto* ref = ChartReference(data)) {
      auto placement = Bounds(node);
      if (!placement || model.doc->slide_transforms.size() >= kMaxDocumentBlocks) return true;
      if (auto chart = ReadChart(model, content.links, ref, [&](Node* fill, size_t accent) {
        return fill ? content.colors.Resolve(fill, true) : content.colors.ThemeColor("accent" + std::to_string(accent + 1));
      }, content.colors.scheme, content.colors.mapping)) {
        Block box;
        Place(model, content, node, *placement, parent, box);
        if (box.shape >= 0) {
          auto* pr = First(First(node, P, "nvGraphicFramePr"), P, "cNvPr");
          chart->description = base::UTF8ToUTF16(Attr(pr, "descr"));
          if (chart->description.empty()) chart->description = base::UTF8ToUTF16(Attr(pr, "name"));
          SlideGeometry item{SlideGeometry::Kind::kRectangle, box.bounds.size(), box.shape, {}, {}, 0};
          content.charts.emplace(box.shape, chart);
          item.chart = std::move(chart);
          model.doc->slide_geometry[model.doc->sections.size() - 1].push_back(std::move(item));
        }
      }
      return true;
    }
    if (content.fixed_objects && !First(data, A, "tbl")) return true;
  }
  if (node->Is(P, "sp") || node->Is(P, "cxnSp")) {
    auto* props = node->First(P, "spPr");
    auto preset = Attr(First(props, A, "prstGeom"), "prst");
    const bool background_fill = node->Is(P, "sp") && Flag(node, "useBgFill");
    if (preset.empty() && Placeholder(node) && (background_fill || First(props, A, "blipFill"))) {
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
      auto* theme_line = StyleMatrixEntry(line_ref, inherited.line_styles);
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
      if (rect && (!custom || !paths.empty()) && (background_fill || fill || image.picture || pattern_fill || stroke ||
          !shading.stops.empty() || (grouped && (group.gradient || group.picture)) || contour_emu > 0)) {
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
          geometry.back().use_slide_background = background_fill;
          geometry.back().stroke_gradient = std::move(stroke_gradient);
          geometry.back().bent_connector = preset == "bentConnector3";
          if ((geometry.back().bent_connector || custom_guides) && editable && !content.fixed_objects &&
              !model.package->signed_package && !model.doc->opening_viewport) {
            const bool connector = node->Is(P, "cxnSp");
            auto* nv = node->First(P, connector ? "nvCxnSpPr" : "nvSpPr");
            auto* locks = First(First(nv, P, connector ? "cNvCxnSpPr" : "cNvSpPr"), A, connector ? "cxnSpLocks" : "spLocks");
            if (!Flag(locks, "noAdjustHandles") && !Flag(locks, "noSelect") &&
                !First(First(nv, P, "cNvPr"), A, "hlinkClick") && GroupAllowsMovement(node->parent)) {
              if (custom_guides) geometry.back().handle = ReadAdjustmentHandles(custom, rect->size, *custom_guides);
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
              face.front_preset = bevel->Attr("prst");
            }
            if (auto* bevel = First(surface, A, "bevelB")) {
              face.back_preset = bevel->Attr("prst");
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
            const auto direction = DrawingLightDirection(props);
            face.light_x = direction.x();
            face.light_y = direction.y();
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
          auto* effect_ref = First(style, A, "effectRef");
          auto* effects = DrawingEffects(props, effect_ref, inherited);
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
          if (grouped && (group.gradient || group.pattern || group.picture)) {
            auto& shape = geometry.back();
            gfx::Transform inverse;
            if ((parent * rect->matrix).GetInverse(&inverse)) {
              shape.group_gradient = group.gradient;
              shape.picture_fill = group.picture;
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
    auto* locks = First(First(node->First(P, "nvPicPr"), P, "cNvPicPr"), A, "picLocks");
    bool selectable = !Flag(locks, "noSelect"), resize = !Flag(locks, "noResize");
    bool aspect = Flag(locks, "noChangeAspect");
    for (auto* owner = node->parent.get(); owner; owner = owner->parent.get()) {
      if (!owner->Is(P, "grpSp")) continue;
      auto* group_locks = First(First(First(owner, P, "nvGrpSpPr"), P, "cNvGrpSpPr"), A, "grpSpLocks");
      selectable &= !Flag(group_locks, "noSelect");
      resize &= !Flag(group_locks, "noResize");
      aspect |= Flag(group_locks, "noChangeAspect");
    }
    auto* source_transform = placement->transform.get();
    if (editable && selectable && !content.fixed_objects && !model.package->signed_package && !model.doc->opening_viewport &&
        !First(props, A, "hlinkClick") && parent.IsInvertible() && shape_properties && source_transform) {
      const auto original = box.bounds.size();
      const auto& matrix = model.doc->slide_transforms.at(box.shape);
      auto shift = [&](float x, float y) {
        auto translation = parent.MapVector(gfx::Vector3dF(x * placement->size.width() / original.width(),
                                                          y * placement->size.height() / original.height(), 0));
        auto rotation = matrix.MapVector(gfx::Vector3dF(x, y, 0));
        return gfx::Vector2dF(translation.x() - rotation.x(), translation.y() - rotation.y());
      };
      model.doc->picture_edits.emplace(box.shape, OfficeDocument::PictureEdit{
          original, resize && First(source_transform, A, "ext"), aspect, shift(.5f, 0), shift(0, .5f)});
      model.doc->picture_sizes.emplace(box.shape, original);
      if (!Flag(locks, "noMove") && GroupAllowsMovement(node->parent) && First(source_transform, A, "off"))
        model.doc->shape_offsets.try_emplace(box.shape);
      if (model.saving) {
        Binding binding{path, shape_properties};
        binding.slide_transform = source_transform;
        model.move_bindings.emplace(box.shape, Model::SlidePlacementBinding{std::move(binding), parent});
      }
    }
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
    auto* style = node->First(P, "style");
    auto* effect_ref = First(style, A, "effectRef");
    auto* effects = DrawingEffects(shape_properties, effect_ref, inherited);
    auto& pictures = model.doc->slide_pictures[model.doc->sections.size() - 1];
    pictures.push_back({std::move(image), box.shape, gif, std::move(mask), box.bounds.size(),
                        paint.picture_origin, paint.tile, ReadSoftEdge(effects)});
    auto& picture = pictures.back();
    auto* nv = First(node->First(P, "nvPicPr"), P, "nvPr");
    picture.video = ReadSlideMediaClip(*model.package, content.links, nv);
    picture.shadow = ReadShadow(effects, "outerShdw", content.colors, content.colors.Resolve(effect_ref, true));
    auto* line = First(shape_properties, A, "ln");
    auto* line_ref = First(style, A, "lnRef");
    auto* theme_line = StyleMatrixEntry(line_ref, inherited.line_styles);
    auto color = theme_line ? content.colors.Resolve(line_ref, true) : std::nullopt;
    picture.stroke = LineColor(line, content.colors, color, LineColor(theme_line, content.colors, color, color));
    if (picture.stroke) {
      auto width = Attr(line, "w");
      if (width.empty()) width = Attr(theme_line, "w");
      int64_t emu;
      if (base::StringToInt64(width, &emu)) picture.stroke_width = std::clamp(emu / 9525., .1, 512.);
      ReadLineDash(theme_line, picture.dash);
      ReadLineDash(line, picture.dash);
    }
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
                if (auto owner = content.shapes.find(frame); owner != content.shapes.end()) style.frame_shape = owner->second;
                if (definition) {
                  for (auto& edge : style.edges) edge.color.reset();
                }
                auto fill = [&](Node* property, std::optional<uint32_t> placeholder = {}) {
                  if (!property) return;
                  if (property->Is(A, "noFill")) {
                    style.fill.reset();
                    style.brush.reset();
                  } else if (property->Is(A, "solidFill")) {
                    if (auto color = content.colors.Resolve(property, true, placeholder)) {
                      style.fill = color;
                      style.brush.reset();
                    }
                  } else if (property->Is(A, "gradFill") || property->Is(A, "pattFill")) {
                    auto brush = std::make_shared<CellBrush>();
                    if (property->Is(A, "gradFill")) brush->gradient = ReadGradient(property, content.colors, placeholder);
                    else brush->pattern = SlidePattern(property, content.colors, placeholder);
                    if (!brush->gradient.stops.empty() || brush->pattern) {
                      style.fill.reset();
                      style.brush = std::move(brush);
                    }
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
                    if (!idx || idx == 1000) {
                      style.fill.reset();
                      style.brush.reset();
                    } else {
                      fill(ThemeFill(fill_ref, inherited), content.colors.Resolve(fill_ref, true));
                    }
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
    auto* locks = ShapeLocks(shape);
    block.editable &= !Flag(locks, "noTextEdit");
    SlideParagraphStyle(inherited, content, node, shape, block, language);
    block.fit_shape_to_text &= !Flag(locks, "noResize");
    block.lock_shape_aspect = Flag(locks, "noChangeAspect");
    if (shape && shape->Is(P, "sp")) {
      auto* props = shape->First(P, "spPr");
      if (!First(props, A, "prstGeom") && !First(props, A, "custGeom")) {
        auto* effects = First(props, A, "effectLst");
        if (!block.mark.shadow) block.mark.shadow = ReadShadow(effects, "outerShdw", content.colors);
        if (!block.mark.inner_shadow) block.mark.inner_shadow = ReadShadow(effects, "innerShdw", content.colors);
      }
      if (auto rect = ShapePlacement(shape, inherited)) {
        Place(model, content, shape, *rect, parent, block);
        auto* geometry = First(props, A, "custGeom");
        if (First(geometry, A, "rect") && block.shape >= 0 && !model.doc->slide_text_rects.contains(block.shape)) {
          std::shared_ptr<Node> source = geometry->Clone(false);
          for (auto tag : {"avLst", "gdLst", "rect"})
            if (auto* part = geometry->First(A, tag)) source->Insert(part->Clone());
          const double sx = rect->size.width() / block.bounds.width(), sy = rect->size.height() / block.bounds.height();
          auto resolve = [source, sx, sy](gfx::Size fitted, const SlideAdjustments& adjustment) {
            gfx::SizeF local(fitted.width() * sx, fitted.height() * sy);
            auto guides = ReadGuides(source.get(), local, adjustment);
            if (!guides) return gfx::Insets();
            auto* box = source->First(A, "rect");
            auto coord = [&](const char* key, double scale) { return GuideValue(*guides, box->Attr(key)) / (9525. * scale); };
            double l = coord("l", sx), t = coord("t", sy), r = coord("r", sx), b = coord("b", sy);
            if (!(l <= r && t <= b && l >= -100000 && t >= -100000 && r <= 100000 && b <= 100000)) return gfx::Insets();
            return gfx::Insets::TLBR(base::ClampRound(t), base::ClampRound(l),
                base::ClampRound(fitted.height() - b), base::ClampRound(fitted.width() - r));
          };
          const auto original = block.bounds.size();
          const auto original_insets = resolve(original, {});
          model.doc->slide_text_rects.emplace(block.shape, [resolve, original, original_insets](gfx::Size fitted, const SlideAdjustments& adj) {
            return fitted == original && adj.empty() ? original_insets : resolve(fitted, adj);
          });
        }
        auto preset = PresetShape(Attr(First(props, A, "prstGeom"), "prst"));
        using Kind = SlideGeometry::Kind;
        if (block.shape >= 0 && (preset == Kind::kPredefinedProcess || preset == Kind::kFlowDocument || preset == Kind::kTerminator || preset == Kind::kInputOutput)) {
          model.doc->slide_text_rects.try_emplace(block.shape, [preset](gfx::Size size, const SlideAdjustments&) {
            const int w = size.width(), h = size.height();
            if (preset == Kind::kFlowDocument) return gfx::Insets::TLBR(0, 0, base::ClampRound(h * (4278. / 21600)), 0);
            if (preset == Kind::kPredefinedProcess) return gfx::Insets::VH(0, base::ClampRound(w / 8.));
            if (preset == Kind::kInputOutput) return gfx::Insets::VH(0, base::ClampRound(w / 5.));
            return gfx::Insets::VH(base::ClampRound(h * (3163. / 21600)), base::ClampRound(w * (1018. / 21600)));
          });
        }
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
    int action_shape = block.shape;
    if (shape && shape->Is(A, "tc")) {
      Node* frame = shape->parent;
      while (frame && !frame->Is(P, "graphicFrame")) frame = frame->parent;
      if (auto found = content.shapes.find(frame); found != content.shapes.end()) action_shape = found->second;
    }
    if (auto it = model.doc->slide_actions.find(model.doc->sections.size() - 1);
        it != model.doc->slide_actions.end() && !it->second.empty() && it->second.back().shape == action_shape) {
      const auto& action = it->second.back();
      if (!action.target.empty()) {
        block.slide_shape_link = 0;
        if (!action.tooltip.empty()) block.link_tips[0] = action.tooltip;
        block.link_targets.push_back(action.target);
      }
      if (!action.hover_target.empty()) {
        block.slide_shape_hover = static_cast<int>(block.link_targets.size());
        block.link_targets.push_back(action.hover_target);
      }
    }
    for (const auto& child : node->children) {
      const bool slide_number = child->Is(A, "fld") && base::EqualsCaseInsensitiveASCII(child->Attr("type"), "slidenum");
      Node* leaf = nullptr;
      if (child->Is(A, "br")) leaf = child.get();
      else if (child->Is(A, "r") || child->Is(A, "fld")) {
        leaf = child->First(A, "t");
        if (!leaf && (slide_number || (child->Is(A, "fld") &&
            base::ToLowerASCII(child->Attr("type")).starts_with("datetime")))) leaf = child.get();
        if (!leaf) block.editable = false;
      } else if (!child->name.empty() && child->name[0] != '#' && child->name[0] != '?' &&
                 !child->Is(A, "pPr") && !child->Is(A, "endParaRPr")) block.editable = false;
      if (!leaf) continue;
      auto* props = child->First(A, "rPr");
      Run run = block.mark;
      run.slide_field = child->Is(A, "fld");
      if (slide_number) run.text = base::NumberToString16(content.slide_number);
      else run.text = child->Is(A, "br") ? u"\n" : base::UTF8ToUTF16(leaf->Value());
      auto run_language = language;
      TextProperties(props, content.colors, run, run_language);
      auto date = SlideDate(child.get(), run_language.primary, content.field_time);
      if (date) run.text = std::move(*date);
      if (slide_number || date)
        model.doc->slide_field_values[model.doc->sections.size() - 1].push_back(run.text);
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
      if (auto hover = SlideLinkTarget(First(props, A, "hlinkMouseOver"), content.links);
          !hover.empty() && !hover.starts_with(kExternalLink)) {
        run.slide_hover_link = static_cast<int>(block.link_targets.size());
        block.link_targets.push_back(std::move(hover));
      }
      ResolveThemeFonts(inherited.fonts, run_language, run);
      binding.leaves.push_back(leaf);
      block.runs.push_back(std::move(run));
    }
    if (!block.runs.empty() && std::ranges::all_of(block.runs, &Run::slide_field)) block.editable = false;
    if (block.runs.empty()) TextProperties(node->First(A, "endParaRPr"), content.colors, block.mark, language);
    if (content.kinsoku && !block.relax_east_asian_breaks && (content.kinsoku_language.empty() ||
        language.primary.empty() || base::EqualsCaseInsensitiveASCII(content.kinsoku_language, language.primary) ||
        base::EqualsCaseInsensitiveASCII(content.kinsoku_language, language.alternate)))
      block.kinsoku = content.kinsoku;
    ResolveThemeFonts(inherited.fonts, language, block.mark);
    ResolveThemeFonts(inherited.fonts, language, block.list_marker);
    if (block.runs.empty()) block.runs.push_back(block.mark);
    if (diagram != model.diagram_paragraphs.end()) {
      block.normal_autofit_scale.reset();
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
    } else if (First(props, A, "gradFill") || First(props, A, "pattFill") || First(props, A, "blipFill")) {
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
        if (auto* picture = First(props, A, "blipFill")) {
          gfx::Size size(std::max(1, base::ClampRound(outer->width())), std::max(1, base::ClampRound(outer->height())));
          auto image = ReadSlidePictureFill(picture, *model.package, content.links, content.colors, {}, size);
          if (image.picture) group.picture = std::make_shared<SlidePictureFill>(std::move(image));
        }
        group.extent = outer->size();
        group.to_slide.Translate(inner->x(), inner->y());
        group.to_slide.Scale(inner->width() / outer->width(), inner->height() / outer->height());
      }
    } else if (First(props, A, "noFill")) {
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
  if ((node->Is(P, "sp") || node->Is(P, "cxnSp")) && !content.fixed_objects && !content.shapes.contains(node)) {
    if (auto placement = ShapePlacement(node, inherited)) {
      if (model.doc->slide_transforms.size() >= kMaxDocumentBlocks) return false;
      Block frame;
      Place(model, content, node, *placement, parent, frame);
    }
  }
  if (title_placeholder) {
    const auto placed = content.shapes.find(node);
    if (placed != content.shapes.end()) {
      auto item = model.doc->slide_shapes.find(placed->second);
      if (item != model.doc->slide_shapes.end()) item->second.title = true;
    }
  }
  if (node->Is(P, "grpSp") && !content.fixed_objects && std::cmp_less(first_member, model.doc->slide_transforms.size())) {
    if (model.doc->slide_transforms.size() >= kMaxDocumentBlocks) return false;
    auto* props = First(node, P, "grpSpPr");
    auto* xfrm = First(props, A, "xfrm");
    auto inner = Coordinates(xfrm, "chOff", "chExt");
    if (inner && Coordinates(xfrm, "off", "ext")) {
      Placement placement{inner->size(), {}};
      placement.matrix.Translate(inner->x(), inner->y());
      Block frame;
      Place(model, content, node, placement, parent, frame);
      if (frame.shape >= 0 && editable && !model.package->signed_package && !model.doc->opening_viewport &&
          GroupAllowsMovement(node) && group_parent.IsInvertible()) {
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

std::vector<SlideGeometry::Path> CustomShapePaths(Node* geometry, gfx::SizeF size) {
  if (size.IsEmpty()) return {};
  auto guides = ReadGuides(geometry, size);
  return guides ? ReadCustomPaths(geometry, size, *guides) : std::vector<SlideGeometry::Path>{};
}

std::shared_ptr<const OfficeDocument> Model::ReadWordDiagram(Node* ids, Node* theme_root, gfx::Size size) {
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
  auto* tree = DiagramTree(*this, links, ids, gfx::SizeF(size), content.colors);
  if (!tree) return {};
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
    auto* normal = First(properties, P, "normalViewPr");
    auto portion = [&](const char* state, const char* region) -> std::optional<double> {
      auto mode = Attr(normal, state);
      if (mode == "minimized") return 0;
      if (mode == "maximized") return 1;
      double size = DrawingPercent(Attr(First(normal, P, region), "sz"), -1, 0, 1);
      return size >= 0 ? std::optional(size) : std::nullopt;
    };
    view.side_fraction = portion("vertBarState", "restoredLeft");
    view.slide_height_fraction = portion("horzBarState", "restoredTop");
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
      doc->show_narration = show->Attr("showNarration").empty() || Flag(show, "showNarration");
      doc->show_animations = show->Attr("showAnimation").empty() || Flag(show, "showAnimation");
      doc->use_slide_timings = show->Attr("useTimings").empty() || Flag(show, "useTimings");
      if (auto* browse = show->First(P, "browse")) {
        doc->browse_show = true;
        doc->browse_scrollbar = browse->Attr("showScrollbar").empty() || Flag(browse, "showScrollbar");
      } else if (auto* kiosk = show->First(P, "kiosk")) {
        doc->kiosk_show = true;
        if (!base::StringToUint(kiosk->Attr("restart"), &doc->kiosk_restart_ms))
          doc->kiosk_restart_ms = 300000;
      }
      doc->loop_slides = doc->kiosk_show || Flag(show, "loop");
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
  std::map<std::string, std::u16string> comment_authors;
  if (const auto* rel = Related(links, "commentAuthors")) {
    auto* authors = package->Part(rel->target);
    if (authors && authors->Is(P, "cmAuthorLst")) {
      for (auto* author : authors->All(P, "cmAuthor"))
        comment_authors.try_emplace(author->Attr("id"), base::UTF8ToUTF16(author->Attr("name")));
    }
  }
  constexpr std::string_view comment_ns = "http://schemas.microsoft.com/office/powerpoint/2018/8/main";
  std::map<std::string, std::u16string> modern_authors;
  for (const auto& [id, rel] : links) {
    if (rel.external || rel.type != "http://schemas.microsoft.com/office/2018/10/relationships/authors") continue;
    auto* authors = package->Part(rel.target);
    if (!authors || authors->uri != comment_ns || authors->Local() != "authorLst") continue;
    for (const auto& author : authors->children)
      if (author->uri == comment_ns && author->Local() == "author")
        modern_authors.emplace(base::ToUpperASCII(author->Attr("id")), base::UTF8ToUTF16(author->Attr("name")));
  }
  size_t comment_count = 0;
  size_t notes_paragraphs = 0;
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
      style.footer_placeholder_enabled = Attr(hf, "ftr").empty() || Flag(hf, "ftr");
      style.number_placeholder_enabled = Attr(hf, "sldNum").empty() || Flag(hf, "sldNum");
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
    constexpr std::string_view modern_type = "http://schemas.microsoft.com/office/2018/10/relationships/comments";
    const Relationship* modern_link = nullptr;
    if (auto* extensions = part->First(P, "extLst")) for (auto* ext : extensions->All(P, "ext")) {
      for (const auto& child : ext->children) {
        if (child->uri != comment_ns || child->Local() != "commentRel") continue;
        auto rel = content.links.find(child->Attr("id", Ns::kOfficeRel));
        if (rel != content.links.end() && !rel->second.external && rel->second.type == modern_type)
          modern_link = &rel->second;
      }
    }
    // Some producers add the part relationship without writing the slide extension.
    if (!modern_link) for (const auto& [id, rel] : content.links) {
      if (rel.external || rel.type != modern_type) continue;
      if (modern_link) { modern_link = nullptr; break; }
      modern_link = &rel;
    }
    auto* modern_comments = modern_link ? package->Part(modern_link->target) : nullptr;
    if (modern_comments && (modern_comments->uri != comment_ns || modern_comments->Local() != "cmLst"))
      modern_comments = nullptr;
    if (const auto* rel = Related(content.links, "comments"); rel && !modern_comments) {
      auto* comments_part = package->Part(rel->target);
      if (comments_part && comments_part->Is(P, "cmLst")) {
        std::map<std::pair<int, int>, WordCommentThread> anchors;
        for (auto* comment : comments_part->All(P, "cm")) {
          auto* pos = comment->First(P, "pos");
          auto* text = comment->First(P, "text");
          if (!pos || !text || comment_count >= kMaxDocumentBlocks) continue;
          ++comment_count;
          // Classic PowerPoint comment positions use slide master coordinates.
          const int x = Units(pos->Attr("x"), 6, 0, 0, doc->paper_width - 20);
          const int y = Units(pos->Attr("y"), 6, 0, 0, doc->paper_height - 20);
          auto& note = anchors[{x, y}].emplace_back();
          auto author = comment_authors.find(comment->Attr("authorId"));
          if (author != comment_authors.end()) note.author = author->second;
          note.text = base::UTF8ToUTF16(text->Value());
        }
        for (auto& [point, comments] : anchors)
          doc->slide_comments[section].push_back({gfx::Point(point.first, point.second),
              std::make_shared<const WordCommentThread>(std::move(comments))});
      }
    }
    const auto* notes_link = Related(content.links, "notesSlide");
    if (!notes_link && doc->can_manage_slides) RegisterNote({NoteKind::kSpeaker, section}, path, nullptr);
    if (const auto* rel = notes_link) {
      auto* notes = package->Part(rel->target);
      auto* shapes = First(First(notes, P, "cSld"), P, "spTree");
      std::vector<Block> paragraphs;
      bool has_text = false;
      SlideLayout notes_style;
      SlideContent notes_content;
      notes_content.colors = content.colors;
      notes_style.fonts = style.fonts;
      if (package->ReadLinks(rel->target, notes_content.links)) {
        if (auto* master_rel = Related(notes_content.links, "notesMaster")) {
          auto* master = package->Part(master_rel->target);
          notes_style.defaults = First(master, P, "notesStyle");
          notes_content.colors.mapping = First(master, P, "clrMap");
          if (package->ReadLinks(master_rel->target, notes_style.master_links)) {
            if (auto* theme_rel = Related(notes_style.master_links, "theme")) {
              auto* theme = First(package->Part(theme_rel->target), A, "themeElements");
              notes_style.fonts = First(theme, A, "fontScheme");
              notes_content.colors.scheme = First(theme, A, "clrScheme");
            }
          }
          Rects unused;
          Placeholders(master, true, {}, unused, notes_style.master_placeholders);
        }
      }
      notes_style.default_links = &notes_style.master_links;
      if (auto* map = First(First(notes, P, "clrMapOvr"), A, "overrideClrMapping"))
        notes_content.colors.mapping = map;
      if (doc->can_manage_slides && shapes && std::ranges::none_of(shapes->All(P, "sp"), [](Node* shape) {
        return Attr(Placeholder(shape), "type") == "body";
      })) RegisterNote({NoteKind::kSpeaker, section}, rel->target, notes);
      if (shapes) for (auto* shape : shapes->All(P, "sp")) {
        if (Attr(Placeholder(shape), "type") != "body") continue;
        auto* body = shape->First(P, "txBody");
        if (!body) {
          if (doc->can_manage_slides) RegisterNote({NoteKind::kSpeaker, section}, rel->target, shape);
          continue;
        }
        if (doc->can_manage_slides) RegisterNote({NoteKind::kSpeaker, section}, rel->target, body);
        const size_t notes_body = paragraphs.size();
        for (auto* paragraph : body->All(A, "p")) {
          if (notes_paragraphs++ >= kMaxDocumentBlocks) return false;
          auto& note = paragraphs.emplace_back();
          note.slide_body = notes_body;
          TextLanguage language;
          SlideParagraphStyle(notes_style, notes_content, paragraph, shape, note, language);
          size_t length = 1;
          ResolveThemeFonts(notes_style.fonts, language, note.list_marker);
          for (const auto& child : paragraph->children) {
            if (!child->Is(A, "br") && !child->Is(A, "r") && !child->Is(A, "fld")) continue;
            if (run_count_ >= 400000) return false;
            ++run_count_;
            Run run = note.mark;
            auto run_language = language;
            TextProperties(child->First(A, "rPr"), notes_content.colors, run, run_language);
            ResolveThemeFonts(notes_style.fonts, run_language, run);
            run.text = child->Is(A, "br") ? u"\n" : base::UTF8ToUTF16(Value(child->First(A, "t")));
            has_text |= run.text.find_first_not_of(u" \t\r\n") != run.text.npos;
            length += run.text.size();
            note.runs.push_back(std::move(run));
          }
          ResolveThemeFonts(notes_style.fonts, language, note.mark);
          if (!AccountText(length)) return false;
        }
      }
      if (has_text) {
        OfficeDocument::NumberSlideParagraphs(paragraphs);
        for (auto& note : paragraphs) {
          if (note.list_marker.text.empty()) continue;
          if (!AccountText(note.list_marker.text.size() + 1)) return false;
          auto marker = std::move(note.list_marker);
          marker.text += u" ";
          if (note.slide_bullet_color) marker.rgb = note.slide_bullet_color;
          if (note.slide_bullet_pixels) marker.size = note.slide_bullet_pixels;
          note.runs.insert(note.runs.begin(), std::move(marker));
        }
        doc->speaker_notes.emplace(section, std::make_shared<const std::vector<Block>>(std::move(paragraphs)));
      }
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
    if (modern_comments) {
      std::map<std::string, int> shapes;
      for (const auto& [owner, index] : content.shapes) for (const auto& child : owner->children) {
        if (auto* nv = First(child.get(), P, "cNvPr")) shapes.emplace(nv->Attr("id"), index);
      }
      auto child_named = [&](Node* node, std::string_view name) -> Node* {
        for (const auto& child : node->children)
          if (child->uri == comment_ns && child->Local() == name) return child.get();
        return nullptr;
      };
      auto read_note = [&](Node* node, WordComment& note) {
        auto author = modern_authors.find(base::ToUpperASCII(node->Attr("authorId")));
        if (author != modern_authors.end()) note.author = author->second;
        auto status = node->Attr("status");
        note.resolved = status == "resolved" || status == "closed";
        if (auto* body = child_named(node, "txBody")) {
          bool first = true;
          for (auto* para : body->All(A, "p")) {
            if (!first) note.text += u'\n';
            first = false;
            for (const auto& run : para->children) {
              if (run->Is(A, "br")) note.text += u'\n';
              else if (run->Is(A, "r") || run->Is(A, "fld"))
                note.text += base::UTF8ToUTF16(Value(run->First(A, "t")));
            }
          }
        }
      };
      constexpr std::string_view moniker_ns = "http://schemas.microsoft.com/office/drawing/2013/main/command";
      for (const auto& cm : modern_comments->children) {
        if (comment_count >= kMaxDocumentBlocks) break;
        if (cm->uri != comment_ns || cm->Local() != "cm") continue;
        auto thread = std::make_shared<WordCommentThread>();
        read_note(cm.get(), thread->emplace_back());
        ++comment_count;
        if (auto* replies = child_named(cm.get(), "replyLst")) for (const auto& reply : replies->children) {
          if (comment_count >= kMaxDocumentBlocks) break;
          if (reply->uri != comment_ns || reply->Local() != "reply") continue;
          auto& note = thread->emplace_back();
          read_note(reply.get(), note);
          note.depth = 1;
          ++comment_count;
        }
        auto* pos = child_named(cm.get(), "pos");
        gfx::Point anchor(Units(Attr(pos, "x"), 9525, 0, -100000, 100000),
                          Units(Attr(pos, "y"), 9525, 0, -100000, 100000));
        int shape = -1;
        for (const auto& monikers : cm->children) {
          if (monikers->uri != moniker_ns || (monikers->Local() != "deMkLst" && monikers->Local() != "txMkLst")) continue;
          for (const auto& item : monikers->children) {
            const auto tag = item->Local();
            if (item->uri != moniker_ns || (tag != "spMk" && tag != "grpSpMk" && tag != "cxnSpMk" &&
                tag != "picMk" && tag != "graphicFrameMk" && tag != "inkMk")) continue;
            auto found = shapes.find(item->Attr("id"));
            if (found != shapes.end()) shape = found->second;
          }
          break;
        }
        if (auto found = doc->slide_shapes.find(shape); found != doc->slide_shapes.end())
          anchor.Offset(base::ClampRound(found->second.bounds.x()), base::ClampRound(found->second.bounds.y()));
        doc->slide_comments[section].push_back({anchor, std::move(thread), shape});
      }
    }
    for (const auto& [id, target] : content.site_geometry) {
      if (Flag(ShapeLocks(target.shape), "noResize")) continue;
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
    if (auto* action = First(transition, P, "sndAc")) {
      if (First(action, P, "endSnd")) doc->slide_sounds.emplace(section, OfficeDocument::SlideSound{});
      else if (auto* start = First(action, P, "stSnd")) {
        if (auto* sound = First(start, P, "snd")) {
          auto link = content.links.find(sound->Attr("embed", Ns::kOfficeRel));
          if (link != content.links.end() && link->second.Is("audio") && !link->second.target.empty())
            doc->slide_sounds.emplace(section, OfficeDocument::SlideSound{link->second.target, Flag(start, "loop")});
        }
      }
    }
    unsigned advance;
    if (!Attr(transition, "advClick").empty() && !Flag(transition, "advClick"))
      doc->slides_without_click_advance.insert(section);
    if (base::StringToUint(Attr(transition, "advTm"), &advance))
      doc->slide_advance_ms.emplace(section, advance);
    auto* visual = SupportedSlideTransition(transition);
    if (visual && (!visual->Is(P, "cut") || Flag(visual, "thruBlk"))) {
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
        if (visual->Is(P, "dissolve")) effect.kind = OfficeDocument::SlideTransition::kDissolve;
        if (visual->Is(P, "strips")) {
          effect.kind = OfficeDocument::SlideTransition::kStrips;
          effect.direction = {-1, -1};
        }
        if (visual->Is(P, "randomBar")) {
          effect.kind = OfficeDocument::SlideTransition::kRandomBar;
          effect.bands_vertical = visual->Attr("dir") == "vert";
        }
        if (visual->Is(P, "plus")) effect.kind = OfficeDocument::SlideTransition::kPlus;
        if (visual->Is(P, "cut")) effect.kind = OfficeDocument::SlideTransition::kCut;
        effect.through_black = visual->Is(P, "fade") && Flag(visual, "thruBlk");
        if (visual->Is(P, "split")) {
          effect.kind = OfficeDocument::SlideTransition::kSplit;
          effect.split_vertical = visual->Attr("orient") == "vert";
          effect.split_out = visual->Attr("dir") != "in";
        }
        if (visual->Is(P, "blinds") || visual->Is(P, "checker")) {
          effect.kind = visual->Is(P, "checker") ? OfficeDocument::SlideTransition::kChecker : OfficeDocument::SlideTransition::kBlinds;
          effect.bands_vertical = visual->Attr("dir") == "vert";
        }
        if (visual->Is(P, "wheel")) {
          effect.kind = OfficeDocument::SlideTransition::kWheel;
          unsigned spokes;
          if (base::StringToUint(visual->Attr("spokes"), &spokes)) {
            constexpr unsigned supported[] = {1, 2, 3, 4, 8};
            effect.spokes = *std::ranges::min_element(supported, {}, [spokes](unsigned n) {
              return n > spokes ? n - spokes : spokes - n;
            });
          }
        }
        if (visual->Is(P, "push")) effect.kind = OfficeDocument::SlideTransition::kPush;
        if (visual->Is(P, "cover")) effect.kind = OfficeDocument::SlideTransition::kCover;
        if (visual->Is(P, "pull")) effect.kind = OfficeDocument::SlideTransition::kPull;
        if (visual->Is(P, "wipe")) effect.kind = OfficeDocument::SlideTransition::kWipe;
        const auto dir = visual->Attr("dir");
        if (dir == "r") effect.direction = {1, 0};
        else if (dir == "u") effect.direction = {0, -1};
        else if (dir == "d") effect.direction = {0, 1};
        else if (dir == "lu" || dir == "ru" || dir == "ld" || dir == "rd")
          effect.direction = {dir.front() == 'l' ? -1 : 1, dir.back() == 'u' ? -1 : 1};
      }
    }
    if (auto* timing = part->First(P, "timing")) {
      OfficeDocument::SlideBuild build;
      ReadSlideBuild(timing, content, *package, {doc->paper_width, doc->paper_height}, build, doc->slide_shapes, doc->slide_pictures[section],
                     base::span(doc->blocks).subspan(block_start), block_start);
      if (!build.animations.empty() || !build.video_cues.empty()) doc->slide_builds.emplace(section, std::move(build));
    }
  }
  if (root->First(P, "embeddedFontLst") && !saving) {
    auto fonts = WordFonts::Read(*package, package->main);
    if (fonts) for (auto& paragraph : doc->blocks) paragraph.embedded_fonts = fonts;
  }
  doc->NumberSlideParagraphs(doc->blocks);
  return true;
}

namespace {
Node* LocalSlideTransform(Node* props, Node* source) {
  auto* xfrm = First(props, A, "xfrm");
  if (!source || xfrm == source || Coordinates(xfrm, "off", "ext")) return xfrm;
  if (!props || !First(source, A, "off") || !First(source, A, "ext")) return nullptr;
  // Materialize inherited geometry only in the slide part being edited.
  if (!xfrm) {
    auto local = std::make_unique<Node>();
    local->uri = source->uri;
    local->name = "crOfficeDrawing:xfrm";
    local->SetAttr("xmlns:crOfficeDrawing", local->uri, "http://www.w3.org/2000/xmlns/");
    xfrm = props->Insert(std::move(local), props->children.empty() ? nullptr : props->children.front().get());
  }
  for (auto key : {"rot", "flipH", "flipV"}) {
    auto value = source->Attr(key);
    if (!value.empty()) xfrm->SetAttr(key, value);
  }
  for (auto tag : {"off", "ext"}) {
    Node* child = xfrm->First(A, tag);
    const bool offset = std::string_view(tag) == "off";
    if (!child) child = xfrm->Add(tag, offset ? xfrm->First(A, "ext") : nullptr);
    for (auto key : {offset ? "x" : "cx", offset ? "y" : "cy"})
      child->SetAttr(key, source->First(A, tag)->Attr(key));
  }
  return xfrm;
}
}  // namespace

bool Model::WritePictureSize(int shape, gfx::Size size) {
  auto it = doc->picture_edits.find(shape);
  auto binding = move_bindings.find(shape);
  if (it == doc->picture_edits.end() || binding == move_bindings.end() || !it->second.Allows(size)) return false;
  auto& properties = binding->second.properties;
  auto* extent = First(LocalSlideTransform(properties.container, properties.slide_transform), A, "ext");
  int64_t cx, cy;
  if (!base::StringToInt64(Attr(extent, "cx"), &cx) || !base::StringToInt64(Attr(extent, "cy"), &cy) ||
      cx <= 0 || cy <= 0) return false;
  const auto original = it->second.original;
  const double w = std::round(double(cx) * size.width() / original.width());
  const double h = std::round(double(cy) * size.height() / original.height());
  if (w < 1 || h < 1 || !base::IsValueInRangeForNumericType<int64_t>(w) ||
      !base::IsValueInRangeForNumericType<int64_t>(h)) return false;
  extent->SetAttr("cx", base::NumberToString(static_cast<int64_t>(w)));
  extent->SetAttr("cy", base::NumberToString(static_cast<int64_t>(h)));
  doc->picture_sizes.at(shape) = size;
  modified.insert(binding->second.properties.part);
  return true;
}

bool Model::WriteShapeOffset(int shape, gfx::Vector2d delta) {
  auto binding = move_bindings.find(shape);
  gfx::Transform inverse;
  if (!doc->shape_offsets.contains(shape) || binding == move_bindings.end() || !binding->second.parent.GetInverse(&inverse)) return false;
  auto local = inverse.MapVector(gfx::Vector3dF(delta.x(), delta.y(), 0));
  auto& properties = binding->second.properties;
  auto* off = First(LocalSlideTransform(properties.container, properties.slide_transform), A, "off");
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
    // Map the endpoints back into the connector's locked local orientation.
    const gfx::PointF center((first.x() + last.x()) * .5f, (first.y() + last.y()) * .5f);
    auto* connector = binding->second.properties.container->parent.get();
    auto* locks = First(First(First(connector, P, "nvCxnSpPr"), P, "cNvCxnSpPr"), A, "cxnSpLocks");
    const bool locked_rotation = Flag(locks, "noRot");
    int angle = 0;
    if (locked_rotation) base::StringToInt(transform->Attr("rot"), &angle);
    gfx::Transform unrotate;
    unrotate.Rotate(-angle / 60000.);
    const auto diagonal = unrotate.MapVector(gfx::Vector3dF(last.x() - first.x(), last.y() - first.y(), 0));
    const double width = std::abs(diagonal.x()), height = std::abs(diagonal.y());
    if (!SetSlideCoordinate(off, "x", center.x() - width / 2) ||
        !SetSlideCoordinate(off, "y", center.y() - height / 2) ||
        !SetSlideCoordinate(ext, "cx", width) || !SetSlideCoordinate(ext, "cy", height)) return false;
    if (!locked_rotation) transform->SetAttr("rot", "0");
    transform->SetAttr("flipH", diagonal.x() < 0 ? "1" : "0");
    transform->SetAttr("flipV", diagonal.y() < 0 ? "1" : "0");
    modified.insert(binding->second.properties.part);
  }
  return true;
}

bool Model::WriteConnectorBend(int shape, const SlideAdjustments& adjustment) {
  auto it = bend_bindings.find(shape);
  if (it == bend_bindings.end()) return false;
  auto* preset = it->second.container.get();
  std::set<std::string> allowed;
  if (preset->Is(A, "custGeom")) {
    auto* handles = preset->First(A, "ahLst");
    if (!handles) return false;
    for (const auto& handle : handles->children) {
      if (!handle->Is(A, "ahXY") && !handle->Is(A, "ahPolar")) continue;
      for (auto ref : {"gdRefX", "gdRefY", "gdRefR", "gdRefAng"}) {
        auto name = handle->Attr(ref);
        if (!name.empty()) allowed.insert(name);
      }
    }
  } else allowed.insert("adj1");
  auto* guides = preset->First(A, "avLst");
  if (!guides && !preset->Is(A, "custGeom")) guides = preset->Add("avLst");
  if (!guides) return false;
  std::map<std::string, Node*> definitions;
  for (auto* guide : guides->All(A, "gd")) definitions.emplace(guide->Attr("name"), guide);
  for (const auto& [name, value] : adjustment) {
    if (!allowed.contains(name) || (preset->Is(A, "custGeom") && !definitions.contains(name))) return false;
    auto*& guide = definitions[name];
    if (!guide) {
      guide = guides->Add("gd");
      guide->SetAttr("name", name);
    }
    guide->SetAttr("fmla", "val " + base::NumberToString(value));
  }
  modified.insert(it->second.part);
  return true;
}

namespace {
std::unique_ptr<Node> BuildSlideFill(const SlideFillEdit& fill, const std::string& drawing_ns) {
  auto paint = std::make_unique<Node>();
  paint->uri = drawing_ns;
  // The data part can use a different prefix from the cached diagram drawing.
  paint->SetAttr("xmlns:a", paint->uri, "http://www.w3.org/2000/xmlns/");
  if (const auto* solid = std::get_if<uint32_t>(&fill)) {
    if (*solid > 0xffffff) return nullptr;
    paint->name = "a:solidFill";
    paint->Add("srgbClr")->SetAttr("val", base::StringPrintf("%06X", *solid));
  } else {
    const auto& paint_spec = std::get<SlideLinearFill>(fill);
    const size_t count = paint_spec.colors.size();
    if (count < 2 || count > 16 || paint_spec.angle < 0 || paint_spec.angle >= 360) return nullptr;
    paint->name = "a:gradFill";
    auto* stops = paint->Add("gsLst");
    auto add_stop = [&](size_t position, uint32_t rgb) {
      auto* stop = stops->Add("gs");
      stop->SetAttr("pos", base::NumberToString(position));
      stop->Add("srgbClr")->SetAttr("val", base::StringPrintf("%06X", rgb));
    };
    for (size_t i = 0; i < count; ++i) {
      const uint32_t rgb = paint_spec.colors[i];
      if (rgb > 0xffffff) return nullptr;
      if (paint_spec.mode == SlideLinearFill::Mode::kGradient) {
        add_stop(i * 100000 / (count - 1), rgb);
      } else {
        // Adjacent bands share a stop position for a hard color boundary.
        add_stop(i * 100000 / count, rgb);
        add_stop((i + 1) * 100000 / count, rgb);
      }
    }
    auto* linear = paint->Add("lin");
    linear->SetAttr("ang", base::NumberToString(paint_spec.angle * 60000));
    linear->SetAttr("scaled", "0");
  }
  return paint;
}

void ApplySlideOutline(Node* properties, const std::string& drawing_ns, const SlideOutlineEdit& outline) {
  auto* line = properties->First(A, "ln");
  if (!line) {
    Node* before = nullptr;
    for (const auto& child : properties->children) {
      if (child->Is(A, "effectLst") || child->Is(A, "effectDag") || child->Is(A, "scene3d") ||
          child->Is(A, "sp3d") || child->Is(A, "extLst")) {
        before = child.get();
        break;
      }
    }
    auto node = std::make_unique<Node>();
    node->uri = drawing_ns;
    node->name = "a:ln";
    node->SetAttr("xmlns:a", drawing_ns, "http://www.w3.org/2000/xmlns/");
    line = properties->Insert(std::move(node), before);
  }
  if (outline.width) line->SetAttr("w", base::NumberToString(std::lround(*outline.width * 9525)));
  if (outline.color) {
    for (auto name : {"noFill", "solidFill", "gradFill", "pattFill"})
      if (auto* prior = line->First(A, name)) line->Take(prior);
    Node* before = line->children.empty() ? nullptr : line->children.front().get();
    line->Add("solidFill", before)->Add("srgbClr")->SetAttr("val", base::StringPrintf("%06X", *outline.color));
  }
}
}  // namespace

bool Model::WriteShapeStyle(int shape, const SlideFillEdit* fill, const SlideOutlineEdit* outline) {
  auto found = fill_bindings.find(shape);
  if (found == fill_bindings.end()) return false;
  auto* props = found->second.container.get();
  auto* geometry = props->First(A, "prstGeom");
  if (!geometry) geometry = props->First(A, "custGeom");
  if (!geometry) return false;

  if (outline && ((!outline->width && !outline->color) || outline->color.value_or(0) > 0xffffff ||
      (outline->width && (!std::isfinite(*outline->width) || *outline->width < 0.1 || *outline->width > 512)))) return false;
  auto paint = fill ? BuildSlideFill(*fill, geometry->uri) : nullptr;
  if (fill && !paint) return false;

  auto replace = [](Node* properties, std::unique_ptr<Node> value) {
    for (auto name : {"noFill", "solidFill", "gradFill", "blipFill", "pattFill", "grpFill"})
      if (auto* prior = properties->First(A, name)) properties->Take(prior);
    Node* before = nullptr;
    for (const auto& child : properties->children) {
      if (child->name.empty() || child->Is(A, "xfrm") || child->Is(A, "prstGeom") || child->Is(A, "custGeom")) continue;
      before = child.get();
      break;
    }
    properties->Insert(std::move(value), before);
  };
  auto apply = [&](Node* properties, std::unique_ptr<Node> value) {
    if (value) replace(properties, std::move(value));
    if (outline) ApplySlideOutline(properties, geometry->uri, *outline);
  };
  if (auto point = diagram_fill_points.find(shape); point != diagram_fill_points.end()) {
    auto* node = point->second.container.get();
    Node* properties = nullptr;
    Node* before = nullptr;
    for (const auto& child : node->children) {
      if (child->uri != node->uri) continue;
      if (child->Local() == "spPr") properties = child.get();
      if (!before && (child->Local() == "t" || child->Local() == "extLst")) before = child.get();
    }
    apply(properties ? properties : node->Add("spPr", before), paint ? paint->Clone() : nullptr);
    modified.insert(point->second.part);
  }
  if (paint && Flag(props->parent.get(), "useBgFill")) props->parent->SetAttr("useBgFill", "0");
  apply(props, std::move(paint));
  modified.insert(found->second.part);
  return true;
}

bool Model::ResizeSlideShape(Binding& binding, const Block& block, gfx::Size size) {
  if (!block.fit_shape_to_text || size.IsEmpty() || size.width() > 100000 || size.height() > 100000 ||
      !binding.slide_transform || block.bounds.IsEmpty()) return false;
  if (block.lock_shape_aspect &&
      std::abs(int64_t(size.width()) * block.bounds.height() - int64_t(size.height()) * block.bounds.width()) >
          (int64_t(block.bounds.width()) + block.bounds.height()) / 2) return false;
  auto* body = binding.container->parent.get();
  Node* props = First(body->parent.get(), P, "spPr");
  if (!props) return false;
  Node* xfrm = LocalSlideTransform(props, binding.slide_transform);
  if (!xfrm) return false;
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
  if (run.kumimoji != original.kumimoji) properties()->SetAttr("kumimoji", run.kumimoji ? "1" : "0");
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
    if (block.original[origin].slide_field) continue;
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
