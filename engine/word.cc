#include "crOffice/engine/model.h"

#include "base/containers/fixed_flat_map.h"
#include "crOffice/engine/word_fonts.h"

#include "base/containers/adapters.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>

#if defined(CROFFICE_ENABLE_MHTML_IMPORT)
#include <camel/camel.h>
#endif
#include <libxml/HTMLparser.h>

#include "third_party/skia/include/core/SkPathBuilder.h"
#include <tuple>

#include "base/i18n/case_conversion.h"
#include "base/i18n/icu_string_conversions.h"
#include "base/i18n/string_compare.h"
#include "third_party/abseil-cpp/absl/time/time.h"
#include "base/i18n/time_formatting.h"
#include "third_party/icu/source/i18n/unicode/coll.h"
#include "third_party/icu/source/common/unicode/stringoptions.h"
#include "base/strings/escape.h"
#include "base/strings/string_split.h"
#include "base/strings/stringprintf.h"
#include "base/strings/string_util.h"
#include "base/numerics/safe_conversions.h"

#include "base/strings/string_number_conversions.h"
#include "base/strings/utf_string_conversions.h"

#include "ui/gfx/geometry/insets.h"
#include "ui/gfx/color_utils.h"
#include "url/gurl.h"

namespace croffice::ooxml {
void InheritWordNamespaces(Node& child, const Node& wrapper);
std::string Model::FormXmlTarget::Value() const {
  if (attribute.empty()) return element->Value();
  for (const auto& a : element->attrs) if (a.name == attribute && a.uri == uri) return a.value;
  return {};
}
namespace {
std::string Val(Node* n, std::string_view key = "val") { return Attr(n, key, W); }
// Strict documents may express the same distance as "612pt" or "8.5in".
int TwipUnits(std::string_view value, double divisor, int fallback, int low, int high) {
  for (auto [suffix, scale] : {std::pair<std::string_view, double>{"pt", 20}, {"in", 1440},
       {"cm", 1440 / 2.54}, {"mm", 1440 / 25.4}, {"pc", 240}, {"pi", 240}}) {
    if (!value.ends_with(suffix)) continue;
    double number;
    if (!base::StringToDouble(value.substr(0, value.size() - suffix.size()), &number) || !std::isfinite(number))
      return fallback;
    return static_cast<int>(std::clamp(std::round(number * scale / divisor), double(low), double(high)));
  }
  return Units(value, divisor, fallback, low, high);
}
bool On(std::string_view v) { return v != "false" && v != "off" && v != "0"; }
std::optional<uint32_t> ReadRgb(const std::string& value) {
  uint32_t rgb;
  if (value.size() == 6 && base::HexStringToUInt(value, &rgb)) return rgb;
  return std::nullopt;
}
struct WordTheme {
  bool open_type_features = false;
  bool no_punctuation_kerning = false;
  raw_ptr<Node> root = nullptr;
  raw_ptr<Node> mapping = nullptr;
  std::map<std::string, std::string> fonts;
  std::map<std::string, uint32_t> colors;
  std::vector<double> line_widths;
};

WordTheme ReadTheme(Node* theme, Node* mapping, const std::string& east_asian, const std::string& bidi) {
  WordTheme result;
  result.root = theme;
  result.mapping = mapping;
  auto* elements = First(theme, A, "themeElements");
  auto* colors = First(elements, A, "clrScheme");
  auto resolve = [&](std::string name) -> std::optional<uint32_t> {
    if (name == "dark1") name = "dk1";
    else if (name == "dark2") name = "dk2";
    else if (name == "light1") name = "lt1";
    else if (name == "light2") name = "lt2";
    else if (name == "hyperlink") name = "hlink";
    else if (name == "followedHyperlink") name = "folHlink";
    auto* entry = First(colors, A, name);
    if (auto* rgb = First(entry, A, "srgbClr")) return ReadRgb(rgb->Attr("val"));
    return ReadRgb(Attr(First(entry, A, "sysClr"), "lastClr"));
  };
  for (const char* name : {"dark1", "dark2", "light1", "light2"})
    if (auto color = resolve(name)) result.colors[name] = *color;
  for (auto [name, slot, fallback] : {std::tuple{"text1", "t1", "dark1"}, {"text2", "t2", "dark2"},
       {"background1", "bg1", "light1"}, {"background2", "bg2", "light2"}, {"accent1", "accent1", "accent1"},
       {"accent2", "accent2", "accent2"}, {"accent3", "accent3", "accent3"}, {"accent4", "accent4", "accent4"},
       {"accent5", "accent5", "accent5"}, {"accent6", "accent6", "accent6"},
       {"hyperlink", "hyperlink", "hyperlink"}, {"followedHyperlink", "followedHyperlink", "followedHyperlink"}}) {
    auto mapped = Val(mapping, slot);
    if (auto color = resolve(mapped.empty() ? fallback : mapped)) result.colors[name] = *color;
  }
  if (auto* lines = First(First(elements, A, "fmtScheme"), A, "lnStyleLst")) {
    for (auto* line : lines->All(A, "ln")) {
      int64_t emu = 0;
      result.line_widths.push_back(base::StringToInt64(line->Attr("w"), &emu) ? emu : 9525.);
    }
  }
  auto& fonts = result.fonts;
  auto* scheme = First(elements, A, "fontScheme");
  for (std::string prefix : {"major", "minor"}) {
    auto* group = First(scheme, A, prefix + "Font");
    if (!group) continue;
    fonts[prefix + "Ascii"] = fonts[prefix + "HAnsi"] = Attr(group->First(A, "latin"), "typeface");
    fonts[prefix + "EastAsia"] = ThemeTypeface(group, "ea", east_asian);
    fonts[prefix + "Bidi"] = ThemeTypeface(group, "cs", bidi);
  }
  return result;
}

std::optional<uint32_t> WordColor(Node* property, const std::string& fallback, const WordTheme& theme, bool fill = false) {
  auto it = theme.colors.find(Val(property, fill ? "themeFill" : "themeColor"));
  if (it == theme.colors.end()) return ReadRgb(fallback);
  const auto tint = Val(property, fill ? "themeFillTint" : "themeTint");
  const auto modifier = tint.empty() ? Val(property, fill ? "themeFillShade" : "themeShade") : tint;
  uint32_t byte;
  if (modifier.size() != 2 || !base::HexStringToUInt(modifier, &byte)) return it->second;
  color_utils::HSL hsl;
  color_utils::SkColorToHSL(SK_ColorBLACK | it->second, &hsl);
  const double factor = byte / 255.;
  hsl.l = tint.empty() ? hsl.l * factor : 1 - (1 - hsl.l) * factor;
  return color_utils::HSLToSkColor(hsl, 255) & 0xffffff;
}

std::optional<WordShading> ReadShading(Node* node, const WordTheme& theme) {
  auto pattern = Val(node);
  if (pattern == "nil") return {};
  auto back = WordColor(node, Val(node, "fill"), theme, true);
  auto ink = WordColor(node, Val(node, "color"), theme);
  if (pattern == "solid") return WordShading{ink.value_or(0)};
  WordShading fill{back.value_or(0xffffff), ink.value_or(0)};
  if (pattern.starts_with("pct") && base::StringToInt(std::string_view(pattern).substr(3), &fill.coverage) &&
      fill.coverage >= 0 && fill.coverage <= 100) {
    fill.pattern = WordShading::kPercent;
  } else {
    fill.coverage = pattern.starts_with("thin") ? 1 : 2;
    auto name = base::ToLowerASCII(pattern);
    if (name.starts_with("thin")) name.erase(0, 4);
    if (name == "horzstripe") fill.pattern = WordShading::kHorizontal;
    else if (name == "vertstripe") fill.pattern = WordShading::kVertical;
    else if (name == "diagstripe") fill.pattern = WordShading::kUp;
    else if (name == "reversediagstripe") fill.pattern = WordShading::kDown;
    else if (name == "horzcross") fill.pattern = WordShading::kCross;
    else if (name == "diagcross") fill.pattern = WordShading::kDiagonalCross;
    else if (!back) return {};
  }
  return fill;
}

std::string ExtensionAttribute(Node* node, std::string_view uri, std::string_view local) {
  if (!node) return {};
  for (const auto& attr : node->attrs) {
    auto name = std::string_view(attr.name);
    if (attr.uri == uri && name.substr(name.rfind(':') + 1) == local) return attr.value;
  }
  return {};
}

constexpr std::string_view kWord14 = "http://schemas.microsoft.com/office/word/2010/wordml";
Node* Word14Child(Node* node, std::string_view name) {
  if (node) for (const auto& child : node->children)
    if (child->uri == kWord14 && child->Local() == name) return child.get();
  return nullptr;
}

struct WordUnderlinePattern {
  std::string_view name;
  Run::LinePattern pattern;
  bool heavy = false;
};
using LinePattern = Run::LinePattern;
constexpr WordUnderlinePattern kWordUnderlines[] = {
    {"thick", LinePattern::kHeavy, true}, {"dotted", LinePattern::kDotted}, {"dottedHeavy", LinePattern::kDotted, true},
    {"dash", LinePattern::kDashed}, {"dashedHeavy", LinePattern::kDashed, true},
    {"dashLong", LinePattern::kLongDash}, {"dashLongHeavy", LinePattern::kLongDash, true},
    {"dotDash", LinePattern::kDotDash}, {"dashDotHeavy", LinePattern::kDotDash, true},
    {"dotDotDash", LinePattern::kDotDotDash}, {"dashDotDotHeavy", LinePattern::kDotDotDash, true},
    {"wave", LinePattern::kWavy}, {"wavyHeavy", LinePattern::kWavy, true}, {"wavyDouble", LinePattern::kDoubleWave}};

CellBorder ReadWordBorder(Node* line, const WordTheme& theme);

ParagraphBorder ReadTextBorder(Node* node, const WordTheme& theme) {
  return {ReadWordBorder(node, theme), Units(Val(node, "space"), 1, 0, 0, 31), Val(node),
          !Val(node, "shadow").empty() && On(Val(node, "shadow")),
          !Val(node, "frame").empty() && On(Val(node, "frame"))};
}

std::optional<uint32_t> WordDrawingColor(Node* color, const WordTheme& theme);

void RunProps(Node* props, bool style, Run& run, const WordTheme& theme) {
  if (!props) return;
  if (auto* node = props->First(W, "bdr")) {
    auto border = ReadTextBorder(node, theme);
    if (border.edge.kind == CellBorder::kAbsent || border.edge.kind == CellBorder::kNil) run.character_border.reset();
    else run.character_border = std::make_shared<ParagraphBorder>(std::move(border));
  }
  for (auto [tag, flag] : {std::pair{"b", &run.bold}, {"bCs", &run.complex_bold}, {"i", &run.italic}, {"iCs", &run.complex_italic}, {"caps", &run.all_caps}, {"smallCaps", &run.small_caps}, {"vanish", &run.hidden}, {"strike", &run.strike}}) {
    if (auto* value = props->First(W, tag)) {
      bool enable = On(Val(value));
      *flag = style ? *flag != enable : enable;
    }
  }
  if (auto* flag = props->First(W, "noProof")) run.no_proof = On(Val(flag));
  if (auto* flag = props->First(W, "specVanish")) run.special_vanish = On(Val(flag));
  if (auto* mark = props->First(W, "em")) {
    const auto type = Val(mark);
    run.emphasis = type == "dot" ? Run::Emphasis::kDot : type == "underDot" ? Run::Emphasis::kUnderDot :
                   type == "circle" ? Run::Emphasis::kCircle : type == "comma" ? Run::Emphasis::kComma : Run::Emphasis::kNone;
  }
  if (auto* value = props->First(W, "dstrike")) {
    run.double_strike = On(Val(value));
    if (run.double_strike) run.strike = false;
  } else if (run.strike && props->First(W, "strike")) run.double_strike = false;
  if (auto* layout = props->First(W, "eastAsianLayout")) {
    auto flag = Val(layout, "combine");
    if (!flag.empty() && On(flag)) run.combined.emplace(Val(layout, "id"), Val(layout, "combineBrackets"));
    else run.combined.reset();
    run.rotated_text = !run.combined && !Val(layout, "vert").empty() && On(Val(layout, "vert"));
  }
  if (auto* fit = props->First(W, "fitText")) {
    int id = 0, width;
    const auto raw_id = Val(fit, "id");
    if ((raw_id.empty() || base::StringToInt(raw_id, &id)) && base::StringToInt(Val(fit), &width) &&
        width >= 0 && width <= 31680) run.fit_text.emplace(id, width);
  }
  if (auto* node = Word14Child(props, "ligatures"); node && theme.open_type_features) {
    constexpr std::array<std::string_view, 16> modes{
        "none", "standard", "contextual", "standardContextual", "historical", "standardHistorical",
        "contextualHistorical", "standardContextualHistorical", "discretional", "standardDiscretional",
        "contextualDiscretional", "standardContextualDiscretional", "historicalDiscretional",
        "standardHistoricalDiscretional", "contextualHistoricalDiscretional", "all"};
    auto mode = std::ranges::find(modes, ExtensionAttribute(node, kWord14, "val"));
    if (mode != modes.end()) run.ligatures = static_cast<uint8_t>(mode - modes.begin());
  }
  if (auto* node = Word14Child(props, "numSpacing"); node && theme.open_type_features) {
    auto mode = ExtensionAttribute(node, kWord14, "val");
    if (mode == "default") run.numeric_spacing = Run::NumericSpacing::kDefault;
    else if (mode == "proportional") run.numeric_spacing = Run::NumericSpacing::kProportional;
    else if (mode == "tabular") run.numeric_spacing = Run::NumericSpacing::kTabular;
  }
  if (auto* node = Word14Child(props, "cntxtAlts"); node && theme.open_type_features)
    run.contextual_alternates = On(ExtensionAttribute(node, kWord14, "val"));
  if (auto* sets = Word14Child(props, "stylisticSets"); sets && theme.open_type_features) {
    run.stylistic_sets = 0;
    for (const auto& child : sets->children) {
      if (child->uri != kWord14 || child->Local() != "styleSet") continue;
      const auto value = ExtensionAttribute(child.get(), kWord14, "val");
      unsigned id;
      if ((value.empty() || On(value)) && base::StringToUint(ExtensionAttribute(child.get(), kWord14, "id"), &id) &&
          id >= 1 && id <= 20) run.stylistic_sets |= 1u << (id - 1);
    }
  }
  if (auto* node = Word14Child(props, "numForm"); node && theme.open_type_features) {
    const auto form = ExtensionAttribute(node, kWord14, "val");
    if (form == "default") run.numeric_form = Run::NumericForm::kDefault;
    else if (form == "lining") run.numeric_form = Run::NumericForm::kLining;
    else if (form == "oldStyle") run.numeric_form = Run::NumericForm::kOldStyle;
  }
  if (auto* kern = props->First(W, "kern")) {
    int half_points;
    if (base::StringToInt(Val(kern), &half_points) && half_points >= 0 && half_points <= 65535) {
      // Word's legacy values 0 and 1 mean disabled and the 12-point threshold.
      if (half_points == 0) run.kerning_threshold = INT_MAX;
      else run.kerning_threshold = half_points == 1 ? 1200 : half_points * 50;
    }
  }
  if (auto* value = props->First(W, "spacing"))
    run.tracking = TwipUnits(Val(value), 1, 0, -31680, 31680) / 15.f;
  if (auto* position = props->First(W, "position"))
    run.word_position = Units(Val(position), 1, run.word_position, -31680, 31680);
  if (auto* snap = props->First(W, "snapToGrid")) run.snap_to_grid = On(Val(snap));
  if (auto* u = props->First(W, "u")) {
    const auto name = Val(u);
    run.underline = Run::ParseUnderline(name).value_or(Run::Underline::kSingle);
    auto pattern = std::ranges::find(kWordUnderlines, name, &WordUnderlinePattern::name);
    run.slide_underline = pattern == std::end(kWordUnderlines) ? LinePattern::kSolid : pattern->pattern;
    run.heavy_underline = pattern != std::end(kWordUnderlines) && pattern->heavy;
    const auto color = WordColor(u, Val(u, "color"), theme);
    run.underline_color = color ? std::optional<uint32_t>(SK_ColorBLACK | *color) : std::nullopt;
  }
  if (auto* highlight = props->First(W, "highlight")) {
    auto value = Val(highlight);
    if (value == "none") run.highlight.reset();
    for (auto [name, rgb] : kWordHighlights)
      if (name == value) run.highlight = rgb;
  }
  run.half_points = Units(Val(props->First(W, "sz")), 1, run.half_points, 1, 3276);
  run.complex_half_points = Units(Val(props->First(W, "szCs")), 1, run.complex_half_points, 1, 3276);
  if (auto* align = props->First(W, "vertAlign")) {
    auto value = Val(align);
    if (value == "baseline") run.baseline = Run::Baseline::kNormal;
    if (value == "superscript") run.baseline = Run::Baseline::kSuperscript;
    if (value == "subscript") run.baseline = Run::Baseline::kSubscript;
  }
  if (auto* color = props->First(W, "color")) run.rgb = WordColor(color, Val(color), theme);
  for (const char* property : {"textFill", "textOutline"}) {
    auto* fill = Word14Child(props, property);
    if (!fill) continue;
    // The Word extension qualifies both elements and attributes. Project its
    // drawing properties into DrawingML without changing the source package.
    Node drawing;
    drawing.uri = "http://schemas.openxmlformats.org/drawingml/2006/main";
    auto project = [&](auto&& self, const Node& from, Node& to) -> void {
      for (const auto& attr : from.attrs)
        if (attr.uri == kWord14) to.SetAttr(attr.name.substr(attr.name.rfind(':') + 1), attr.value);
      for (const auto& child : from.children)
        if (child->uri == kWord14) self(self, *child, *to.Add(child->Local()));
    };
    project(project, *fill, drawing);
    auto color = [&](Node* owner) -> std::optional<uint32_t> {
      if (!owner) return {};
      for (const auto& child : owner->children)
        if (auto value = WordDrawingColor(child.get(), theme)) return value;
      return {};
    };
    if (fill->Local() == "textOutline") {
      auto ink = color(drawing.First(A, "solidFill"));
      auto outline = std::make_shared<WordTextOutline>();
      if (auto* grad = drawing.First(A, "gradFill")) {
        auto gradient = ReadDrawingGradient(grad, color);
        if (!gradient.stops.empty()) {
          ink = gradient.stops.front().second;
          outline->gradient = std::make_shared<SlideGradient>(std::move(gradient));
        }
      }
      if (drawing.First(A, "noFill")) {
        run.text_line.reset();
        run.outline_style.reset();
      } else if (ink) {
        int64_t width = 0;
        if (!base::StringToInt64(drawing.Attr("w"), &width)) width = 0;
        ReadLineDash(&drawing, outline->dash);
        if (outline->gradient || outline->dash.preset != DrawingLinePattern::Dash::kSolid || !outline->dash.intervals.empty()) {
          outline->source = drawing.Clone();
          run.outline_style = std::move(outline);
        } else run.outline_style.reset();
        run.text_line.emplace(*ink, static_cast<float>(std::clamp(width / 9525., 0., 512.)));
      }
      continue;
    }
    run.text_no_fill = !!drawing.First(A, "noFill");
    run.text_alpha = 255;
    run.text_gradient.reset();
    if (auto* solid = drawing.First(A, "solidFill")) {
      if (auto value = color(solid)) {
        run.rgb = *value & 0xffffff;
        run.text_alpha = SkColorGetA(*value);
        run.text_no_fill = !run.text_alpha;
        if (run.text_no_fill) run.text_alpha = 255;  // Keep an opaque mask for the outline pass.
      }
    } else if (auto* grad = drawing.First(A, "gradFill")) {
      auto gradient = ReadDrawingGradient(grad, color);
      if (!gradient.stops.empty()) run.text_gradient = std::make_shared<SlideGradient>(std::move(gradient));
    }
  }
  auto* fonts = props->First(W, "rFonts");
  auto apply = [&](std::string_view explicit_name, std::string_view theme_name, std::string& family) {
    const auto slot = Val(fonts, theme_name);
    auto found = theme.fonts.find(slot);
    auto value = found != theme.fonts.end() && !found->second.empty() ? found->second : Val(fonts, explicit_name);
    // A direct Latin theme reference overrides an inherited family even when
    // the package omits its theme. Use the classic Office theme as a fallback.
    if (value.empty()) {
      if (slot == "minorAscii" || slot == "minorHAnsi") value = "Calibri";
      if (slot == "majorAscii" || slot == "majorHAnsi") value = "Cambria";
    }
    if (!value.empty()) family = std::move(value);
  };
  apply("ascii", "asciiTheme", run.family);
  apply("hAnsi", "hAnsiTheme", run.high_ansi_family);
  apply("eastAsia", "eastAsiaTheme", run.east_asian_family);
  apply("cs", "cstheme", run.complex_family);
  const auto hint = Val(fonts, "hint");
  if (!hint.empty()) run.east_asian_hint = hint == "eastAsia";
  if (auto lang = Val(props->First(W, "lang")); !lang.empty()) run.language = std::move(lang);
  const auto language = Val(props->First(W, "lang"), "eastAsia");
  if (!language.empty()) run.east_asian_language = language;
  if (auto bidi = Val(props->First(W, "lang"), "bidi"); !bidi.empty()) run.bidi_language = std::move(bidi);
  if (!language.empty()) run.korean_language = base::StartsWith(language, "ko", base::CompareCase::INSENSITIVE_ASCII);
  if (!language.empty()) run.chinese_language = base::StartsWith(language, "zh", base::CompareCase::INSENSITIVE_ASCII);
  if (auto* cs = props->First(W, "cs")) run.complex_script = On(Val(cs));
  if (auto* rtl = props->First(W, "rtl")) run.rtl = On(Val(rtl));
  const int size = (run.complex_script || run.rtl) && run.complex_half_points
      ? run.complex_half_points : run.half_points;
  if (size) run.size = std::clamp((size * 2 + 1) / 3, 1, 512);
}

ParagraphFormat::TabStop::Leader ReadTabLeader(Node* tab) {
  using Leader = ParagraphFormat::TabStop::Leader;
  const auto name = Val(tab, "leader");
  if (name == "dot") return Leader::kDot;
  if (name == "hyphen") return Leader::kHyphen;
  if (name == "underscore") return Leader::kUnderscore;
  if (name == "heavy") return Leader::kHeavy;
  if (name == "middleDot") return Leader::kMiddleDot;
  return Leader::kNone;
}

void ParagraphProps(Node* props, Block& block, const WordTheme& theme) {
  if (auto* level = First(props, W, "outlineLvl")) block.outline = Units(Val(level), 1, 9, 0, 9);
  if (auto* node = First(props, W, "framePr")) {
    auto frame = std::make_shared<WordFrame>();
    for (const auto& attr : node->attrs)
      if (Namespace(attr.uri) == W) frame->properties[attr.name.substr(attr.name.rfind(':') + 1)] = attr.value;
    auto distance = [&](const char* key) { return TwipUnits(Val(node, key), 15, 0, -100000, 100000); };
    const auto drop = Val(node, "dropCap");
    if (drop == "drop" || drop == "margin") {
      frame->drop_lines = Units(Val(node, "lines"), 1, 1, 1, 10);
      frame->margin_cap = drop == "margin";
    }
    frame->width = distance("w");
    frame->height = distance("h");
    frame->x = distance("x");
    frame->y = distance("y");
    frame->horizontal_space = std::max(0, distance("hSpace"));
    frame->vertical_space = std::max(0, distance("vSpace"));
    frame->horizontal = Val(node, "hAnchor");
    frame->vertical = Val(node, "vAnchor");
    frame->x_align = Val(node, "xAlign");
    frame->y_align = Val(node, "yAlign");
    frame->wrap = Val(node, "wrap");
    frame->height_rule = Val(node, "hRule");
    block.frame = std::move(frame);
  }
  if (auto* flag = First(props, W, "suppressAutoHyphens")) block.suppress_hyphens = On(Val(flag));
  if (auto* flag = First(props, W, "kinsoku")) block.relax_east_asian_breaks = !On(Val(flag));
  if (auto* flag = First(props, W, "topLinePunct")) block.compress_start_punctuation = On(Val(flag));
  if (auto* flag = First(props, W, "overflowPunct")) block.hang_punctuation = On(Val(flag));
  if (auto* wrap = First(props, W, "wordWrap")) block.break_latin_words = !On(Val(wrap));
  if (auto* snap = First(props, W, "snapToGrid")) block.snap_lines = On(Val(snap));
  if (auto* num = First(props, W, "numPr")) {
    block.num_id = Units(Val(num->First(W, "numId")), 1, block.num_id, 0, INT_MAX);
    block.level = Units(Val(num->First(W, "ilvl")), 1, block.level, 0, 8);
  }
  if (auto* shading = First(props, W, "shd")) block.paragraph_fill = ReadShading(shading, theme);
  if (auto* borders = First(props, W, "pBdr")) {
    auto edges = block.paragraph_borders ? *block.paragraph_borders : ParagraphBorders{};
    constexpr std::array names{"left", "right", "top", "bottom", "between", "bar"};
    for (size_t side = 0; side < edges.size(); ++side) {
      if (auto* border = borders->First(W, names[side])) edges[side] = ReadTextBorder(border, theme);
    }
    block.paragraph_borders = std::make_shared<ParagraphBorders>(std::move(edges));
  }
  if (auto* spacing = First(props, W, "spacing")) {
    block.line = TwipUnits(Val(spacing, "line"), 1, block.line, 0, 48000);
    const auto rule = Val(spacing, "lineRule");
    if (rule == "auto") block.line_rule = ParagraphFormat::LineRule::kAuto;
    if (rule == "exact") block.line_rule = ParagraphFormat::LineRule::kExact;
    if (rule == "atLeast") block.line_rule = ParagraphFormat::LineRule::kAtLeast;
    block.before_lines = Units(Val(spacing, "beforeLines"), 1, block.before_lines, 0, 320000);
    block.after_lines = Units(Val(spacing, "afterLines"), 1, block.after_lines, 0, 320000);
    if (auto value = Val(spacing, "beforeAutospacing"); !value.empty()) block.auto_before = On(value);
    if (auto value = Val(spacing, "afterAutospacing"); !value.empty()) block.auto_after = On(value);
    block.space_before = TwipUnits(Val(spacing, "before"), 15, block.space_before, 0, 3200);
    block.space_after = TwipUnits(Val(spacing, "after"), 15, block.space_after, 0, 3200);
  }
  if (auto* latin = First(props, W, "autoSpaceDE")) block.auto_space_latin = On(Val(latin));
  if (auto* digits = First(props, W, "autoSpaceDN")) block.auto_space_digits = On(Val(digits));
  if (auto* contextual = First(props, W, "contextualSpacing")) block.contextual_spacing = On(Val(contextual));
  if (auto* adjust = First(props, W, "adjustRightInd")) block.adjust_right_indent = On(Val(adjust));
  if (auto* mirror = First(props, W, "mirrorIndents")) block.mirror_indents = On(Val(mirror));
  if (auto* align = First(props, W, "textAlignment")) {
    using Align = ParagraphFormat::TextAlignment;
    const auto value = Val(align);
    block.text_alignment = value == "top" ? Align::kTop : value == "center" ? Align::kCenter :
                           value == "bottom" ? Align::kBottom : value == "baseline" ? Align::kBaseline : Align::kAuto;
  }
  if (auto* bidi = First(props, W, "bidi")) block.bidi = On(Val(bidi));
  if (auto* ind = First(props, W, "ind")) {
    for (bool rtl : {false, true}) {
      for (bool right : {false, true}) {
        auto& side = block.word_side_indents[rtl][right];
        const char* physical = right ? "right" : "left";
        const char* logical = rtl == right ? "start" : "end";
        side.pixels = TwipUnits(Val(ind, physical), 15, side.pixels, -3200, 3200);
        side.pixels = TwipUnits(Val(ind, logical), 15, side.pixels, -3200, 3200);
        auto text = Val(ind, std::string(logical) + "Chars");
        if (text.empty()) text = Val(ind, std::string(physical) + "Chars");
        int chars;
        if (base::StringToInt(text, &chars)) {
          if (chars) side.chars = std::clamp(chars, -32000, 32000);
          else side.chars.reset();
        }
      }
    }
    for (bool hanging : {false, true}) {
      const char* name = hanging ? "hanging" : "firstLine";
      int sign = hanging ? -1 : 1;
      if (!Val(ind, name).empty()) {
        block.first_indent = sign * TwipUnits(Val(ind, name), 15, 0, 0, 3200);
      }
      auto chars = Val(ind, std::string(name) + "Chars");
      if (!chars.empty()) {
        const int amount = Units(chars, 1, 0, 0, 32000);
        if (amount) block.first_indent_chars = sign * amount;
        else block.first_indent_chars.reset();
      }
    }
  }
  block.left_indent = block.word_side_indents[block.bidi][0].pixels;
  block.right_indent = block.word_side_indents[block.bidi][1].pixels;
  if (auto* flag = First(props, W, "widowControl")) block.widow_control = On(Val(flag));
  if (auto* flag = First(props, W, "keepLines")) block.keep_lines = On(Val(flag));
  if (auto* flag = First(props, W, "suppressLineNumbers")) block.suppress_line_numbers = On(Val(flag));
  if (auto* flag = First(props, W, "keepNext")) block.keep_next = On(Val(flag));
  if (auto* tabs = First(props, W, "tabs")) {
    for (auto* tab : tabs->All(W, "tab")) {
      const int twips = TwipUnits(Val(tab, "pos"), 1, 0, -122880, 122880);
      const auto type = Val(tab);
      using Tab = ParagraphFormat::TabStop;
      if (type == "clear") {
        block.bar_tabs.erase(twips);
        block.tabs.erase(twips);
        continue;
      }
      if (type == "bar") {
        block.tabs.erase(twips);
        block.bar_tabs.insert(twips);
        continue;
      }
      Tab::Alignment alignment;
      if (type == "start" || type == "left" || type == "num") alignment = Tab::kStart;
      else if (type == "end" || type == "right") alignment = Tab::kEnd;
      else if (type == "center") alignment = Tab::kCenter;
      else if (type == "decimal") alignment = Tab::kDecimal;
      else continue;
      block.bar_tabs.erase(twips);
      block.tabs.insert_or_assign(twips, Tab{alignment, ReadTabLeader(tab)});
    }
    block.right_tab = 0;
    block.right_leader = ParagraphFormat::TabStop::Leader::kNone;
    if (block.tabs.size() == 1 && block.tabs.begin()->second.alignment == ParagraphFormat::TabStop::kEnd) {
      block.right_tab = std::max(0, static_cast<int>(std::round(block.tabs.begin()->first / 15.)));
      block.right_leader = block.tabs.begin()->second.leader;
    }
  }
  if (auto* jc = First(props, W, "jc")) block.alignment = Val(jc);
  if (auto* b = First(props, W, "pageBreakBefore")) block.page_break = On(Val(b));
}

std::u16string StyleKey(std::string_view name) {
  return base::i18n::FoldCase(base::UTF8ToUTF16(name));
}

using WordProperties = std::map<std::u16string, std::shared_ptr<const std::u16string>>;

WordProperties ReadWordProperties(Package& package, std::map<std::string, base::Time>& dates,
                                  WordProperties& builtins) {
  Relationships links;
  WordProperties properties;
  if (!package.ReadLinks("", links)) return properties;
  for (const auto& [id, link] : links) {
    if (link.external) continue;
    const bool core = link.type == "http://schemas.openxmlformats.org/package/2006/relationships/metadata/core-properties";
    const bool custom = link.Is("custom-properties") || link.Is("customProperties");
    if (!core && !custom && !link.Is("extended-properties") && !link.Is("extendedProperties")) continue;
    auto* part = package.Part(link.target);
    if (!part) continue;
    for (const auto& item : part->children) {
      if (item->name.empty()) continue;
      auto name = custom ? item->Attr("name") : std::string(item->Local());
      Node* value = item.get();
      if (custom) {
        if (item->Local() != "property") continue;
        value = nullptr;
        for (const auto& v : item->children) if (!v->name.empty()) { value = v.get(); break; }
      } else if (core) {
        if ((item->uri == "http://purl.org/dc/terms/" && (name == "created" || name == "modified")) ||
            (item->uri == part->uri && name == "lastPrinted")) {
          absl::Time instant;
          if (absl::ParseTime(absl::RFC3339_full, item->Value(), &instant, nullptr))
            dates[name] = base::Time::UnixEpoch() + base::Microseconds(absl::ToUnixMicros(instant));
        }
        if ((name == "creator" || name == "title" || name == "subject") &&
            item->uri == "http://purl.org/dc/elements/1.1/") {
          if (name == "creator") name = "Author";
          builtins[StyleKey(name)] = std::make_shared<const std::u16string>(base::UTF8ToUTF16(item->Value()));
        }
        else if ((name == "description" && item->uri == "http://purl.org/dc/elements/1.1/") ||
                 ((name == "keywords" || name == "lastModifiedBy") && item->uri == part->uri)) {
          if (name == "description") name = "Comments";
          else if (name == "lastModifiedBy") name = "LastSavedBy";
          builtins[StyleKey(name)] = std::make_shared<const std::u16string>(base::UTF8ToUTF16(item->Value()));
        }
        else if (name == "revision" && item->uri == part->uri) {
          name = "RevisionNumber";
          builtins[StyleKey("REVNUM")] = std::make_shared<const std::u16string>(base::UTF8ToUTF16(item->Value()));
        }
      }
      if (!core && !custom && name == "TotalTime" && item->uri == part->uri) {
        int minutes;
        if (base::StringToInt(base::TrimWhitespaceASCII(item->Value(), base::TRIM_ALL), &minutes) && minutes >= 0)
          builtins[StyleKey("EDITTIME")] = std::make_shared<const std::u16string>(base::NumberToString16(minutes));
      }
      if (value && !name.empty() && std::ranges::none_of(value->children, [](const auto& v) { return !v->name.empty(); }))
        properties[StyleKey(name)] = std::make_shared<const std::u16string>(base::UTF8ToUTF16(value->Value()));
    }
  }
  return properties;
}

struct Styles {
  mutable std::optional<WordFieldLocale> formula_locale;
  mutable std::shared_ptr<const Run> last_run_base;

  std::shared_ptr<const Run> CharacterBase(const Run& inherited, std::string id) const {
    Run resolved = inherited;
    resolved.character_style = std::move(id);
    Apply(resolved.character_style, resolved, nullptr);
    resolved.chinese_charset = chinese_fonts.contains(resolved.east_asian_family);
    if (!last_run_base || *last_run_base != resolved)
      last_run_base = std::make_shared<const Run>(std::move(resolved));
    return last_run_base;
  }
  Styles(Node* root, WordTheme fonts, Node* numbering, Node* font_table) : theme(std::move(fonts)) {
    if (font_table) {
      for (auto* font : font_table->All(W, "font")) {
        auto charset = base::ToUpperASCII(Val(font->First(W, "charset")));
        if (charset == "86" || charset == "88") chinese_fonts.insert(Val(font, "name"));
      }
    }
    if (numbering) {
      for (auto* abstract : numbering->All(W, "abstractNum"))
        abstracts.emplace(Val(abstract, "abstractNumId"), abstract);
      for (auto* num : numbering->All(W, "num"))
        numbers.emplace(Units(Val(num, "numId"), 1, -1, -1, INT_MAX), num);
    }
    base.no_punctuation_kerning = theme.no_punctuation_kerning;
    base.kerning_threshold = INT_MAX;
    base.contextual_alternates = false;
    if (!theme.open_type_features) base.ligatures = 0;
    base.family = base.high_ansi_family = base.east_asian_family = base.complex_family = "Times New Roman";
    auto* defaults = First(root, W, "docDefaults");
    RunProps(First(First(defaults, W, "rPrDefault"), W, "rPr"), false, base, theme);
    paragraph_defaults = First(First(defaults, W, "pPrDefault"), W, "pPr");
    if (!root) return;
    for (auto* style : root->All(W, "style")) {
      auto id = Val(style, "styleId");
      by_id.emplace(id, style);
      if (Val(style, "type") == "table" && !Val(style, "default").empty() && On(Val(style, "default")))
        default_table = id;
      const bool character = Val(style, "type") == "character";
      if (!character && Val(style, "type") != "paragraph") continue;
      auto& names = character ? character_names : paragraph_names;
      names.try_emplace(StyleKey(id), id);
      names.try_emplace(StyleKey(Val(style->First(W, "name"))), id);
      for (const auto& alias : base::SplitString(Val(style->First(W, "aliases")), ",", base::TRIM_WHITESPACE, base::SPLIT_WANT_NONEMPTY))
        names.try_emplace(StyleKey(alias), id);
      if (!character && !Val(style, "default").empty() && On(Val(style, "default")))
        default_paragraph = id;
    }
  }
  void Apply(std::string id, Run& run, Block* block) const {
    std::vector<Node*> chain;
    std::set<std::string> seen;
    while (!id.empty() && seen.insert(id).second) {
      auto it = by_id.find(id);
      if (it == by_id.end() || chain.size() >= 128) break;
      chain.push_back(it->second);
      id = Val(it->second->First(W, "basedOn"));
    }
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
      RunProps((*it)->First(W, "rPr"), true, run, theme);
      if (block) {
        ParagraphProps((*it)->First(W, "pPr"), *block, theme);
        if (First((*it)->First(W, "pPr"), W, "outlineLvl")) block->style_outline = block->outline;
        auto name = base::ToLowerASCII(Val((*it)->First(W, "name")));
        if (name == "title" || base::EqualsCaseInsensitiveASCII(Val(*it, "styleId"), "Title"))
          block->title_style = true;
        if (name.size() == 9 && name.starts_with("heading ") && name[8] >= '1' && name[8] <= '9') {
          block->heading_style = true;
          if (!First((*it)->First(W, "pPr"), W, "outlineLvl") && block->style_outline == 9)
            block->style_outline = block->outline = name[8] - '1';
        }
      }
    }
  }
  using ParagraphCache = std::map<std::string, std::pair<Block, Run>>;
  const std::pair<Block, Run>& Paragraph(std::string id, base::span<Node* const> table_styles = {},
                                        ParagraphCache* table_cache = nullptr) {
    if (id.empty()) id = default_paragraph;
    if (!by_id.contains(id)) id.clear();
    auto [it, inserted] = (table_cache ? *table_cache : paragraphs).try_emplace(std::move(id));
    if (inserted) {
      auto& [block, run] = it->second;
      run = base;
      block.auto_space_latin = block.auto_space_digits = true;
      block.hang_punctuation = true;
      block.default_tab = default_tab;
      block.ignore_numbering_indent = ignore_numbering_indent;
      block.compression = compression;
      block.page_rgb = page_rgb;
      block.yen_for_backslash = yen_for_backslash;
      block.space_for_underline = space_for_underline;
      block.split_page_break_mark = split_page_break_mark;
      block.trim_underlined_spaces = trim_underlined_spaces;
      block.justify_soft_breaks = justify_soft_breaks;
      block.balance_space_width = balance_space_width;
      block.fixed_auto_spacing = fixed_auto_spacing;
      block.embedded_fonts = embedded_fonts;
      block.hyphen_zone = hyphen_zone;
      block.consecutive_hyphen_limit = consecutive_hyphen_limit;
      block.auto_hyphenation = auto_hyphenation;
      block.hyphenate_caps = hyphenate_caps;
      block.decimal_symbol = decimal_symbol;
      ParagraphProps(paragraph_defaults, block, theme);
      for (auto* style : table_styles) {
        ParagraphProps(style->First(W, "pPr"), block, theme);
        RunProps(style->First(W, "rPr"), false, run, theme);
      }
      Apply(it->first, run, &block);
      block.style = it->first;
      auto style = by_id.find(block.style);
      if (style != by_id.end()) block.next_style = Val(style->second->First(W, "next"));
      if (!by_id.contains(block.next_style) || Val(by_id.at(block.next_style), "type") != "paragraph")
        block.next_style = block.style;
      block.mark = run;
      block.mark.properties = Run::Properties::kParagraphStyle;
    }
    return it->second;
  }
  void List(OfficeDocument& doc, Block& block, const Run& inherited, bool style_level = true) {
    auto num = numbers.find(block.num_id);
    if (block.num_id <= 0 || num == numbers.end()) return;
    auto [entry, inserted] = list_sources.try_emplace(block.num_id);
    auto& levels = entry->second;
    if (inserted) {
      std::vector<std::pair<Node*, Node*>> chain;
      std::set<int> seen;
      for (auto current = num; current != numbers.end() && seen.insert(current->first).second;) {
        auto abstract = abstracts.find(Val(current->second->First(W, "abstractNumId")));
        if (abstract == abstracts.end()) break;
        chain.emplace_back(abstract->second, current->second);
        const auto link = Val(abstract->second->First(W, "numStyleLink"));
        if (link.empty()) break;
        auto style = by_id.find(link);
        std::set<Node*> style_chain;
        current = numbers.end();
        while (style != by_id.end() && Val(style->second, "type") == "numbering" &&
               style_chain.insert(style->second).second) {
          auto* num_properties = First(style->second->First(W, "pPr"), W, "numPr");
          if (auto* num_id = First(num_properties, W, "numId")) {
            int id;
            if (base::StringToInt(Val(num_id), &id)) current = numbers.find(id);
            break;
          }
          const auto parent = Val(style->second->First(W, "basedOn"));
          if (parent.empty()) break;
          style = by_id.find(parent);
        }
      }
      for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        const auto [abstract, instance] = *it;
        auto restart = ExtensionAttribute(abstract, "http://schemas.microsoft.com/office/word/2012/wordml", "restartNumberingAfterBreak");
        if (!restart.empty()) restart_after_section[block.num_id] = On(restart);
        for (auto* level : abstract->All(W, "lvl")) {
          int i = Units(Val(level, "ilvl"), 1, -1, -1, 9);
          if (i >= 0 && i < 9) levels[i].first = level;
        }
        for (auto* over : instance->All(W, "lvlOverride")) {
          int i = Units(Val(over, "ilvl"), 1, -1, -1, 9);
          if (i < 0 || i >= 9) continue;
          if (auto* replacement = over->First(W, "lvl")) levels[i].first = replacement;
          if (auto* start = over->First(W, "startOverride")) levels[i].second = start;
        }
      }
    }
    if (style_level && !block.style.empty()) {
      for (int i = 0; i < 9; ++i) {
        if (Val(First(levels[i].first, W, "pStyle")) == block.style) {
          block.level = i;
          break;
        }
      }
    }
    if (!levels[block.level].first) return;
    if (!doc.list_levels.contains({block.num_id, block.level})) {
      for (int i = 0; i < 9; ++i) {
        const auto& [level, start] = levels[i];
        if (!level) continue;
        auto& definition = doc.list_levels[{block.num_id, i}];
        definition.restart_after_section = restart_after_section[block.num_id];
        definition.start = Units(Val(start ? start : level->First(W, "start")), 1, 0, 0, INT_MAX);
        definition.format = Val(level->First(W, "numFmt"));
        definition.pattern = base::UTF8ToUTF16(Val(level->First(W, "lvlText")));
        const auto picture = picture_bullets.find(Val(level->First(W, "lvlPicBulletId")));
        if (picture != picture_bullets.end() && !definition.pattern.empty()) {
          auto bullet = std::make_shared<WordPictureBullet>(picture->second);
          bullet->count = base::saturated_cast<int>(std::ranges::count_if(definition.pattern, [](char16_t c) {
            return !U16_IS_TRAIL(c);
          }));
          definition.picture = std::move(bullet);
        }
        definition.restart = Units(Val(level->First(W, "lvlRestart")), 1, i, 0, 9);
        if (definition.restart > i) definition.restart = i;
        definition.legal = level->First(W, "isLgl") && On(Val(level->First(W, "isLgl")));
      }
    }
    Node* level = levels[block.level].first;
    ParagraphProps(level->First(W, "pPr"), block, theme);
    block.word_bullet_image = doc.list_levels.at({block.num_id, block.level}).picture;
    block.list_suffix = Val(level->First(W, "suff"));
    block.list_alignment = Val(level->First(W, "lvlJc"));
    block.list_marker = inherited;
    RunProps(level->First(W, "rPr"), false, block.list_marker, theme);
    block.list_marker.chinese_charset = chinese_fonts.contains(block.list_marker.east_asian_family);
  }

  std::map<std::string, WordPictureBullet> picture_bullets;
  std::map<std::u16string, int> named_lists;
  std::map<int, bool> restart_after_section;
  std::map<int, std::array<std::pair<Node*, Node*>, 9>> list_sources;
  std::set<std::string> chinese_fonts;
  std::map<std::string, Node*> abstracts;
  std::map<int, Node*> numbers;
  int next_html_list = INT_MAX;
  std::shared_ptr<WordFonts> embedded_fonts;
  mutable std::optional<WordProperties> properties;
  mutable WordProperties core_fields;
  mutable std::map<std::string, base::Time> core_dates;
  WordProperties variables;
  std::map<std::string, std::shared_ptr<std::pair<std::u16string, std::u16string>>> prohibited;
  bool strict_japanese = false;
  WordTheme theme;
  std::string integral_limits, nary_limits;
  std::string math_family = "Cambria Math", math_alignment = "centerGroup", break_binary, break_subtraction;
  bool display_math_defaults = true;
  int math_left_margin = 0, math_right_margin = 0;
  int math_wrap_indent = 96;
  bool math_wrap_right = false, small_fractions = false;
  mutable std::map<std::string, std::string> math_fonts;
  const std::string& ResolveMathFont(const std::string& name) const {
    auto [it, inserted] = math_fonts.try_emplace(name);
    if (inserted) it->second = WordFonts::MathFamily(embedded_fonts.get(), name);
    return it->second;
  }
  Run base;
  ParagraphFormat::Compression compression = ParagraphFormat::Compression::kNone;
  uint32_t page_rgb = 0xffffff;
  bool yen_for_backslash = false;
  bool space_for_underline = false, split_page_break_mark = false;
  bool trim_underlined_spaces = true;
  bool justify_soft_breaks = true, balance_space_width = false;
  bool ignore_numbering_indent = false;
  int default_tab = 48;
  bool fixed_auto_spacing = false;
  float hyphen_zone = 0;
  unsigned consecutive_hyphen_limit = 0;
  bool auto_hyphenation = false, hyphenate_caps = true;
  char16_t decimal_symbol = u'.';
  raw_ptr<Node> paragraph_defaults = nullptr;
  std::string default_paragraph, default_table;
  std::map<std::string, Node*> by_id;
  std::map<std::u16string, std::string> paragraph_names, character_names;
  ParagraphCache paragraphs;
};

constexpr std::string_view kWps = "http://schemas.microsoft.com/office/word/2010/wordprocessingShape";
constexpr std::string_view kWpg = "http://schemas.microsoft.com/office/word/2010/wordprocessingGroup";
constexpr std::string_view kWp = "http://schemas.openxmlformats.org/drawingml/2006/wordprocessingDrawing";
constexpr std::string_view kStrictWp = "http://purl.oclc.org/ooxml/drawingml/wordprocessingDrawing";

struct InlineObjects {
  Bookmark start{};
  std::vector<Node*> boxes;
  bool has_drawing = false;
  bool story_drawing = false;
  bool has_body_field = false;
  std::vector<Node*> shapes;
};

void CollectWordObjects(Node* node, InlineObjects& objects) {
  if ((node->uri == "urn:schemas-microsoft-com:vml" && node->Local() == "shape") ||
      (node->uri == kWps && node->Local() == "wsp"))
    objects.shapes.push_back(node);
  if (node->uri == kWps && node->Local() == "linkedTxbx") {
    objects.boxes.push_back(node);
    return;
  }
  if (node->Is(W, "txbxContent")) {
    Node* parent = node->parent;
    if (parent && ((parent->uri == "urn:schemas-microsoft-com:vml" && parent->Local() == "textbox") ||
                   (parent->uri == "http://schemas.microsoft.com/office/word/2010/wordprocessingShape" &&
                    parent->Local() == "txbx"))) {
      objects.boxes.push_back(node);
    }
    return;
  }
  if (IsAlternate(*node)) {
    if (auto* branch = SelectBranch(*node)) CollectWordObjects(branch, objects);
    return;
  }
  if (node->Local() == "extLst") return;
  for (const auto& child : node->children) CollectWordObjects(child.get(), objects);
}

Node* DrawingChild(Node* parent, std::string_view local, std::string_view uri,
                   std::string_view strict_uri = {}) {
  if (!parent) return nullptr;
  for (const auto& child : parent->children) {
    if (child->Local() == local &&
        (child->uri == uri || (!strict_uri.empty() && child->uri == strict_uri)))
      return child.get();
  }
  return nullptr;
}


void ReadObjectPreview(Model& model, Node* object, const Run& run, Block& block) {
  if (run.hidden) return;
  constexpr std::string_view vml = "urn:schemas-microsoft-com:vml";
  auto* ole = DrawingChild(object, "OLEObject", "urn:schemas-microsoft-com:office:office");
  if (!ole) return;
  for (const auto& shape : object->children) {
    if (shape->uri != vml || shape->Local() != "shape" ||
        (!ole->Attr("ShapeID").empty() && ole->Attr("ShapeID") != shape->Attr("id"))) continue;
    auto* image = DrawingChild(shape.get(), "imagedata", vml);
    auto rel = model.links.find(Attr(image, "id", Ns::kOfficeRel));
    if (rel == model.links.end() || !rel->second.Is("image")) continue;
    auto style = ShapeStyle(shape.get());
    auto length = [&](const char* name, const char* original) {
      double fallback = TwipUnits(Val(object, original), 15, 0, 0, 8192);
      return base::ClampRound(std::clamp(ShapeUnit(style[name], fallback), 0., 8192.));
    };
    gfx::Size size(length("width", "dxaOrig"), length("height", "dyaOrig"));
    if (size.IsEmpty()) continue;
    InlinePicture preview{rel->second.target, size, base::UTF8ToUTF16(shape->Attr("alt")), block.runs.size()};
    preview.word_position = run.word_position;
    block.pictures.push_back(std::move(preview));
    return;
  }
}

std::optional<uint32_t> ShapePaint(Node* props, Node* ref, const WordTheme& theme);

std::optional<uint32_t> WordDrawingColor(Node* color, const WordTheme& theme) {
  if (!color) return {};
  std::optional<uint32_t> rgb;
  if (color->Is(A, "srgbClr")) rgb = ReadRgb(color->Attr("val"));
  else if (color->Is(A, "prstClr")) rgb = PresetColor(color->Attr("val"));
  else if (color->Is(A, "sysClr")) rgb = ReadRgb(color->Attr("lastClr"));
  else if (color->Is(A, "schemeClr")) {
    auto key = Attr(color, "val");
    if (key == "hlink") key = "hyperlink";
    if (key == "folHlink") key = "followedHyperlink";
    if (key == "tx1") key = "text1";
    if (key == "tx2") key = "text2";
    if (key == "bg1") key = "background1";
    if (key == "bg2") key = "background2";
    if (key == "lt1") key = "light1";
    if (key == "dk1") key = "dark1";
    if (key == "lt2") key = "light2";
    if (key == "dk2") key = "dark2";
    auto found = theme.colors.find(key);
    if (found == theme.colors.end()) return {};
    rgb = found->second;
  } else rgb = DrawingComponentColor(color);
  if (!rgb) return {};
  return ApplyDrawingColorTransforms(color, SK_ColorBLACK | *rgb);
}

WordRelativeSize ReadRelativeSize(Node* anchor) {
  constexpr std::string_view ns = "http://schemas.microsoft.com/office/word/2010/wordprocessingDrawing";
  auto read = [&](const char* container, const char* field) {
    auto* node = DrawingChild(anchor, container, ns);
    return WordRelativeSize::Axis{Attr(node, "relativeFrom"),
        DrawingPercent(Value(DrawingChild(node, field, ns)), 0, 0, 1000)};
  };
  return {read("sizeRelH", "pctWidth"), read("sizeRelV", "pctHeight")};
}

std::string BindMovableDrawing(Model& model, Node* anchor) {
  if (!anchor || !model.doc->can_edit_word_charts || model.page_story || model.doc->original_preview ||
      !model.move_ranges.empty() || !model.permission_text.empty()) return {};
  // Write only a normal body anchor with explicit offsets. Leave alignment
  // choices, protected controls and revision wrappers intact.
  auto* drawing = anchor->parent.get();
  auto* run = drawing ? drawing->parent.get() : nullptr;
  auto* para = run ? run->parent.get() : nullptr;
  auto* body = para ? para->parent.get() : nullptr;
  if (!body || !body->Is(W, "body") || !para->Is(W, "p") || !run->Is(W, "r") ||
      !drawing->Is(W, "drawing") || anchor->Local() != "anchor" ||
      (anchor->uri != kWp && anchor->uri != kStrictWp)) return {};
  auto child = [&](Node* parent, const char* name) { return DrawingChild(parent, name, anchor->uri); };
  auto id = Attr(child(anchor, "docPr"), "id");
  if (id.empty() || (!anchor->Attr("locked").empty() && On(anchor->Attr("locked"))) ||
      (!anchor->Attr("simplePos").empty() && On(anchor->Attr("simplePos"))) ||
      !child(child(anchor, "positionH"), "posOffset") || !child(child(anchor, "positionV"), "posOffset")) return {};
  auto [entry, inserted] = model.movable_word_drawings.emplace(id, anchor);
  if (!inserted && entry->second != anchor) { entry->second = nullptr; return {}; }
  return id;
}

Node* WordPictureFrame(Node* drawing) {
  auto* frame = DrawingChild(drawing, "inline", kWp, kStrictWp);
  return frame ? frame : DrawingChild(drawing, "anchor", kWp, kStrictWp);
}

Node* DrawingPicture(Node* graphic_data) {
  return DrawingChild(graphic_data, "pic", "http://schemas.openxmlformats.org/drawingml/2006/picture",
                      "http://purl.oclc.org/ooxml/drawingml/picture");
}

void ReadPicture(Model& model, Node* drawing, size_t before_run, Block& block, int position, const WordTheme& theme) {
  if (auto it = model.imported_word_pictures.find(drawing); it != model.imported_word_pictures.end()) {
    auto& image = block.pictures.emplace_back(it->second);
    image.before_run = before_run;
    image.word_position = position;
    return;
  }
  auto* shape = WordPictureFrame(drawing);
  if (!shape) return;
  const bool floating = shape->Local() == "anchor";
  Node* data = First(First(shape, A, "graphic"), A, "graphicData");
  Node* pic = DrawingPicture(data);
  auto* reference = ChartReference(data);
  auto* diagram_ids = DrawingChild(data, "relIds", "http://schemas.openxmlformats.org/drawingml/2006/diagram",
                                   "http://purl.oclc.org/ooxml/drawingml/diagram");
  const auto imported = model.imported_drawing_parts.find(drawing);
  if (imported != model.imported_drawing_parts.end()) {
    reference = nullptr;
    diagram_ids = nullptr;
  }
  if (!pic && !reference && !diagram_ids) return;
  Node* fill = pic ? DrawingChild(pic, "blipFill", pic->uri) : nullptr;
  Node* blip = First(fill, A, "blip");
  std::string target, svg;
  std::shared_ptr<OfficeChart> chart;
  if (reference) {
    chart = ReadChart(model, model.links, reference, [&](Node* fill, size_t accent) -> std::optional<uint32_t> {
      if (fill) return ShapePaint(nullptr, fill, theme);
      auto it = theme.colors.find("accent" + std::to_string(accent + 1));
      return it == theme.colors.end() ? std::nullopt : std::optional(SK_ColorBLACK | it->second);
    }, First(First(theme.root, A, "themeElements"), A, "clrScheme"), theme.mapping);
    if (!chart) return;
  } else if (imported != model.imported_drawing_parts.end()) {
    target = imported->second.bitmap;
    svg = imported->second.svg;
  } else if (pic) {
    target = EmbeddedImage(*model.package, model.links, blip, false);
    svg = EmbeddedSvg(*model.package, model.links, blip);
    if (target.empty() && svg.empty()) return;
  }
  Node* extent = DrawingChild(shape, "extent", shape->uri);
  gfx::Size size(Units(Attr(extent, "cx"), 9525, 0, 0, 8192),
                 Units(Attr(extent, "cy"), 9525, 0, 0, 8192));
  auto relative = floating ? ReadRelativeSize(shape) : WordRelativeSize{};
  if (floating && size.IsEmpty()) {
    const auto fallback = relative.Resolve(WordSection{}, 1, size);
    if (!size.width()) size.set_width(fallback.width());
    if (!size.height()) size.set_height(fallback.height());
  }
  if (size.IsEmpty()) return;
  InlinePicture image{target, size, base::UTF8ToUTF16(Attr(DrawingChild(shape, "docPr", shape->uri), "descr")),
                      before_run, PictureSource(fill)};
  ReadPictureEffects(image, blip, [&](Node* node) { return WordDrawingColor(node, theme); });
  image.svg_part = std::move(svg);
  if (pic) {
    auto* xfrm = First(DrawingChild(pic, "spPr", pic->uri), A, "xfrm");
    int angle = 0;
    if (base::StringToInt(Attr(xfrm, "rot"), &angle))
      image.word_picture_rotation = (angle % 21600000) / 60000.f;
    const auto horizontal = Attr(xfrm, "flipH"), vertical = Attr(xfrm, "flipV");
    image.word_flip_x = horizontal == "1" || horizontal == "true";
    image.word_flip_y = vertical == "1" || vertical == "true";
  }
  if (chart) {
    image.word_chart_id = Attr(DrawingChild(shape, "docPr", shape->uri), "id");
    image.word_chart_type = "other";
    const auto link = model.links.find(reference->Attr("id", Ns::kOfficeRel));
    if (link != model.links.end()) {
      auto* group = EditableChartGroup(First(model.package->Part(link->second.target), Ns::kChart, "chart"));
      if (group && group->Is(Ns::kChart, "pieChart")) image.word_chart_type = "pie";
      else if (group && Attr(First(group, Ns::kChart, "grouping"), "val") == "clustered")
        image.word_chart_type = "columnClustered";
    }
  }
  image.chart = std::move(chart);
  if (diagram_ids) {
    image.diagram = model.ReadWordDiagram(diagram_ids, theme.root, size);
    if (!image.diagram) return;
  }
  auto effect_extent = [&](Node* parent) {
    auto* e = DrawingChild(parent, "effectExtent", shape->uri);
    auto edge = [&](const char* name) { return Units(Attr(e, name), 9525, 0, 0, 32000); };
    return gfx::Insets::TLBR(edge("t"), edge("l"), edge("b"), edge("r"));
  };
  image.effect_extent = effect_extent(shape);
  if (!floating) {
    image.word_position = position;
    block.pictures.push_back(std::move(image));
    return;
  }
  auto child = [&](Node* node, const char* name) { return DrawingChild(node, name, shape->uri); };
  if (auto* props = child(shape, "docPr"); props && On(props->Attr("hidden")) && !props->Attr("hidden").empty()) return;
  auto& object = block.floating_pictures.emplace_back();
  object.allow_overlap = shape->Attr("allowOverlap").empty() || On(shape->Attr("allowOverlap"));
  object.layout_in_cell = !shape->Attr("layoutInCell").empty() && On(shape->Attr("layoutInCell"));
  object.relative_size = std::move(relative);
  object.image = std::move(image);
  auto axis = [&](const char* tag, FloatingPicture::Axis& axis) {
    auto* pos = child(shape, tag);
    axis.relative = Attr(pos, "relativeFrom");
    axis.align = Value(child(pos, "align"));
    axis.offset = Units(Value(child(pos, "posOffset")), 9525, 0, -100000, 100000);
  };
  axis("positionH", object.horizontal);
  axis("positionV", object.vertical);
  if (imported == model.imported_drawing_parts.end()) object.move_id = BindMovableDrawing(model, shape);
  if (shape->Attr("simplePos") == "1" || shape->Attr("simplePos") == "true") {
    auto* pos = child(shape, "simplePos");
    object.horizontal = {"page", {}, Units(Attr(pos, "x"), 9525, 0, -100000, 100000)};
    object.vertical = {"page", {}, Units(Attr(pos, "y"), 9525, 0, -100000, 100000)};
  }
  auto* wrap = child(shape, "wrapSquare");
  if (wrap) {
    object.wrap = FloatingPicture::Wrap::kSquare;
    object.wrap_side = wrap->Attr("wrapText");
  } else if ((wrap = child(shape, "wrapTopAndBottom"))) {
    object.wrap = FloatingPicture::Wrap::kTopBottom;
  } else if ((wrap = child(shape, "wrapTight")) || (wrap = child(shape, "wrapThrough"))) {
    object.wrap = wrap->Local() == "wrapTight" ? FloatingPicture::Wrap::kTight : FloatingPicture::Wrap::kThrough;
    object.wrap_side = wrap->Attr("wrapText");
    if (object.wrap_side.empty()) object.wrap_side = "bothSides";
    auto* polygon = child(wrap, "wrapPolygon");
    if (polygon && polygon->children.size() <= 4096) {
      for (const auto& vertex : polygon->children) {
        if (vertex->uri != wrap->uri) continue;
        if (vertex->Local() != (object.contour.empty() ? "start" : "lineTo")) {
          object.contour.clear();
          break;
        }
        int x, y;
        if (!base::StringToInt(vertex->Attr("x"), &x) || !base::StringToInt(vertex->Attr("y"), &y)) {
          object.contour.clear();
          break;
        }
        object.contour.emplace_back(x / 21600.f, y / 21600.f);
      }
    }
    if (object.contour.size() < 3) {
      object.contour.clear();
      object.wrap = FloatingPicture::Wrap::kSquare;
    }
  }
  auto dist = [&](const char* key) {
    return Units(Attr(wrap, key), 9525, Units(shape->Attr(key), 9525, 0, 0, 32000), 0, 32000);
  };
  object.distance = gfx::Insets::TLBR(dist("distT"), dist("distL"), dist("distB"), dist("distR"));
  if (object.wrap == FloatingPicture::Wrap::kSquare || object.wrap == FloatingPicture::Wrap::kTopBottom) {
    const auto effects = wrap && child(wrap, "effectExtent") ? effect_extent(wrap) : object.image.effect_extent;
    object.distance += effects;
  }
  object.behind = shape->Attr("behindDoc") == "1" || shape->Attr("behindDoc") == "true";
  base::StringToUint(shape->Attr("relativeHeight"), &object.order);
}

void ReadCommentBody(Node* node, WordComment& comment, Node*& paragraph, bool& first, const WordTheme& theme) {
  if (node->Is(W, "p")) {
    if (!first) comment.text += u'\n';
    first = false;
    paragraph = node;
  } else if (node->Is(W, "t")) {
    comment.text += base::UTF8ToUTF16(node->Value());
    return;
  } else if (node->Is(W, "tab")) comment.text += u'\t';
  else if (node->Is(W, "br") || node->Is(W, "cr")) comment.text += u'\n';
  else if (node->Is(W, "del") || node->Is(W, "moveFrom")) return;
  if (IsAlternate(*node)) {
    if (auto* branch = SelectBranch(*node)) ReadCommentBody(branch, comment, paragraph, first, theme);
    return;
  }
  const size_t start = comment.text.size();
  for (const auto& child : node->children) ReadCommentBody(child.get(), comment, paragraph, first, theme);
  if (node->Is(W, "r") && start < comment.text.size()) {
    auto* properties = node->First(W, "rPr");
    auto* weight = First(properties, W, "b");
    if (!weight) weight = First(properties, W, "bCs");
    auto* color = First(properties, W, "color");
    const bool bold = weight && On(Val(weight));
    const auto rgb = WordColor(color, Val(color), theme);
    if (bold || rgb) comment.styles.push_back({gfx::Range(start, comment.text.size()), bold, rgb});
  }
}

Node* ReadCommentThreads(Model& model, Node* comments, Node* extension, bool writable, const WordTheme& theme,
                         const std::optional<DocumentEdits::CommentReply>& reply) {
  if (!comments || !comments->Is(W, "comments")) return nullptr;
  Node* reply_parent = nullptr;
  struct Entry {
    std::string id;
    WordComment content;
    std::vector<size_t> replies;
    bool is_reply = false;
  };
  std::vector<Entry> entries;
  std::map<std::string, size_t> paragraphs;
  for (auto* item : comments->All(W, "comment")) {
    std::string id = Val(item, "id");
    if (id.empty()) continue;
    auto& entry = entries.emplace_back();
    entry.id = std::move(id);
    entry.content.comment_id = entry.id;
    entry.content.author = base::UTF8ToUTF16(Val(item, "author"));
    Node* last = nullptr;
    bool first = true;
    ReadCommentBody(item, entry.content, last, first, theme);
    const auto paragraph = last ? ExtensionAttribute(last, kWord14, "paraId") : std::string();
    entry.content.can_reply = writable && last;
    entry.content.can_set_author = writable;
    if (reply && entry.id == reply->parent_id) reply_parent = last;
    entry.content.paragraph_id = base::ToUpperASCII(paragraph);
    entry.content.can_resolve = writable && extension && !paragraph.empty();
    if (!paragraph.empty()) paragraphs.emplace(base::ToUpperASCII(paragraph), entries.size() - 1);
  }
  constexpr std::string_view ns = "http://schemas.microsoft.com/office/word/2012/wordml";
  if (extension && extension->uri == ns && extension->Local() == "commentsEx") {
    for (const auto& ex : extension->children) {
      if (ex->uri != ns || ex->Local() != "commentEx") continue;
      auto child = paragraphs.find(base::ToUpperASCII(ExtensionAttribute(ex.get(), ns, "paraId")));
      if (child != paragraphs.end()) {
        const auto done = ExtensionAttribute(ex.get(), ns, "done");
        entries[child->second].content.resolved = !done.empty() && On(done);
      }
      auto parent = paragraphs.find(base::ToUpperASCII(ExtensionAttribute(ex.get(), ns, "paraIdParent")));
      if (child == paragraphs.end() || parent == paragraphs.end() || child == parent || entries[child->second].is_reply) continue;
      entries[parent->second].replies.push_back(child->second);
      entries[child->second].is_reply = true;
    }
  }
  for (size_t root = 0; root < entries.size(); ++root) {
    if (entries[root].is_reply) continue;
    auto thread = std::make_shared<WordCommentThread>();
    model.doc->word_comments.emplace(entries[root].id, thread);
    std::vector<std::pair<size_t, size_t>> pending{{root, 0}};
    while (!pending.empty()) {
      auto [index, depth] = pending.back();
      pending.pop_back();
      auto& item = entries[index];
      item.content.depth = depth;
      model.comment_threads.emplace(item.id, thread);
      thread->push_back(std::move(item.content));
      for (auto child_index : base::Reversed(item.replies)) pending.emplace_back(child_index, depth + 1);
    }
  }
  return reply_parent;
}

void ReadRangeBoundary(Model& model, Node* node, Bookmark position) {
  if (node->Is(W, "commentRangeStart") || node->Is(W, "commentRangeEnd")) {
    const auto id = Val(node, "id");
    if (!id.empty() && model.comment_threads.contains(id)) {
      auto& range = model.doc->comment_ranges[id];
      (node->Is(W, "commentRangeStart") ? range.start : range.end) = position;
    }
    return;
  }
  const auto id = Val(node, "id");
  if (node->Is(W, "bookmarkEnd")) {
    auto it = model.open_bookmarks.find(id);
    if (it != model.open_bookmarks.end()) {
      model.doc->bookmark_ends.emplace(it->second, position);
      model.open_bookmarks.erase(it);
    }
    return;
  }
  const auto name = Val(node, "name");
  if (!name.empty() && model.doc->bookmarks.try_emplace(name, position).second && !id.empty()) {
    model.open_bookmarks[id] = name;
    const auto first = Val(node, "colFirst"), last = Val(node, "colLast");
    if (!first.empty() || !last.empty()) {
      int begin, end;
      if (!base::StringToInt(first, &begin) || !base::StringToInt(last, &end) || begin < 0 || end < begin)
        begin = end = -1;
      model.doc->bookmark_columns.emplace(name, std::pair{begin, end});
    }
  }
}

struct WordField {
  std::string instruction;
  bool result = false;
  bool emitted = false;
  bool locked = false;
  bool dirty = false;
  raw_ptr<Node> start = nullptr;
  std::shared_ptr<WordCaptionField> caption;
  raw_ptr<Node> toc_separator = nullptr;
  bool checkbox_emitted = false;
  int field_character_size = 0;
  size_t form_result_id = SIZE_MAX;
  std::shared_ptr<WordFormChoices> text_input;
  bool has_cached_text = false;
  std::shared_ptr<size_t> reference_length;
  std::shared_ptr<WordPropertyField> property;
  std::string button_target;
  bool nested = false;
  bool button_displayed = false, macro_button = false, suppress_button = false;
  std::vector<std::pair<size_t, size_t>> hidden_instruction;
  struct InstructionBookmark { size_t offset; std::string name; bool start; };
  std::vector<InstructionBookmark> instruction_bookmarks;
  std::shared_ptr<const Run> instruction_style;
  raw_ptr<Node> instruction_run = nullptr;
  Bookmark position{};
  raw_ptr<Node> separator = nullptr;
  std::map<size_t, WordPropertyField::Condition::Operand> condition_refs;
  bool unsupported_condition = false;
};

std::vector<std::string_view> FieldTokens(std::string_view code) {
  std::vector<std::string_view> tokens;
  while (!(code = base::TrimWhitespaceASCII(code, base::TRIM_LEADING)).empty()) {
    if (code.front() == '"') {
      code.remove_prefix(1);
      const auto end = code.find('"');
      if (end == code.npos) return {};
      tokens.push_back(code.substr(0, end));
      code.remove_prefix(end + 1);
    } else {
      const auto end = code.find_first_of(base::kWhitespaceASCII);
      tokens.push_back(code.substr(0, end));
      code.remove_prefix(tokens.back().size());
    }
  }
  return tokens;
}

bool HasInlineFieldResult(const WordField& field, const InlineObjects& objects, const Block& block) {
  // Updating tables of contents, form controls and field buttons uses separate bindings.
  if (!field.result || field.toc_separator || field.form_result_id != SIZE_MAX ||
      field.macro_button || field.suppress_button || !field.button_target.empty()) return false;
  const auto first = field.position.first_run;
  return first >= objects.start.first_run && first - objects.start.first_run < block.runs.size() &&
         block.runs.back().field_content;
}

bool ReadingCondition(const WordField& field) {
  auto code = base::TrimWhitespaceASCII(std::string_view(field.instruction), base::TRIM_LEADING);
  const auto name = code.substr(0, code.find_first_of(base::kWhitespaceASCII));
  return !field.result && (base::EqualsCaseInsensitiveASCII(name, "IF") || base::EqualsCaseInsensitiveASCII(name, "COMPARE"));
}

bool DirectProperty(std::string_view name) {
  return name == "AUTHOR" || name == "TITLE" || name == "SUBJECT" || name == "EDITTIME" ||
         name == "REVNUM" || name == "LASTSAVEDBY" || name == "KEYWORDS" || name == "COMMENTS";
}

std::shared_ptr<const std::u16string> FieldPropertyValue(const Styles& styles, Package& package, const std::vector<std::string_view>& words,
                                                         const std::string& language) {
  const auto code = base::ToUpperASCII(words.front());
  if (code != "DOCVARIABLE" && !styles.properties) styles.properties = ReadWordProperties(package, styles.core_dates, styles.core_fields);
  const auto& values = code == "DOCVARIABLE" ? styles.variables : *styles.properties;
  const bool builtin = DirectProperty(code);
  std::shared_ptr<const std::u16string> value;
  if (builtin) {
    auto it = styles.core_fields.find(StyleKey(code));
    if (code == "EDITTIME" && it == styles.core_fields.end()) return {};
    value = it == styles.core_fields.end() ? std::make_shared<const std::u16string>() : it->second;
  }
  else {
    auto it = values.find(StyleKey(words[1]));
    if (it == values.end()) return {};
    value = it->second;
  }
  for (size_t i = builtin ? 1 : 2; i < words.size(); ++i) {
    if (words[i] != "\\*" || ++i == words.size()) return {};
    if (base::EqualsCaseInsensitiveASCII(words[i], "MERGEFORMAT") ||
        ((code == "REVNUM" || code == "EDITTIME") && base::EqualsCaseInsensitiveASCII(words[i], "Arabic"))) continue;
    if (base::EqualsCaseInsensitiveASCII(words[i], "Upper"))
      value = std::make_shared<const std::u16string>(base::i18n::ToUpper(*value));
    else if (base::EqualsCaseInsensitiveASCII(words[i], "Lower"))
      value = std::make_shared<const std::u16string>(base::i18n::ToLower(*value));
    else if (base::EqualsCaseInsensitiveASCII(words[i], "FirstCap") || base::EqualsCaseInsensitiveASCII(words[i], "Caps")) {
      icu::UnicodeString text(value->data(), value->size());
      uint32_t options = U_TITLECASE_NO_LOWERCASE;
      if (base::EqualsCaseInsensitiveASCII(words[i], "FirstCap")) options |= U_TITLECASE_WHOLE_STRING;
      text.toTitle(nullptr, icu::Locale(language.empty() ? nullptr : language.c_str()), options);
      if (text.isBogus()) return {};
      value = std::make_shared<const std::u16string>(text.getBuffer(), text.length());
    } else return {};
  }
  return value;
}

bool FieldNumberSwitch(std::string_view token, WordFieldNumber& format) {
  if (token == "ALPHABETIC") format = WordFieldNumber::kUpperLetter;
  else if (token == "alphabetic") format = WordFieldNumber::kLowerLetter;
  else if (token == "ROMAN") format = WordFieldNumber::kUpperRoman;
  else if (token == "roman") format = WordFieldNumber::kLowerRoman;
  else if (base::EqualsCaseInsensitiveASCII(token, "Ordinal")) format = WordFieldNumber::kOrdinal;
  else if (base::EqualsCaseInsensitiveASCII(token, "ARABIC")) format = WordFieldNumber::kArabic;
  else return base::EqualsCaseInsensitiveASCII(token, "MERGEFORMAT");
  return true;
}

bool ClockSwitches(WordPropertyField& field, const std::vector<std::string_view>& words, bool date) {
  for (size_t i = 1; i < words.size(); ++i) {
    const auto token = words[i];
    if (token == "\\@" && i + 1 < words.size() && words[i+1].size() <= 256) field.picture = words[++i];
    else if (token == "\\*" && i + 1 < words.size() && base::EqualsCaseInsensitiveASCII(words[i+1], "MERGEFORMAT")) ++i;
    else if (date && (token == "\\h" || token == "\\s")) field.calendar = token.substr(1);
    else if (!date || token != "\\l") return false;
  }
  return true;
}

void FinishConditionOperand(WordField& parent, WordField& nested, const Styles& styles, Package& package) {
  const auto words = FieldTokens(nested.instruction);
  bool valid = !nested.locked && words.size() >= 2 && base::EqualsCaseInsensitiveASCII(words[0], "REF");
  std::string picture;
  for (size_t i = 2; valid && i < words.size(); ++i) {
    if (words[i] == "\\#") {
      valid = picture.empty() && ++i < words.size() && !words[i].empty() && words[i].size() <= 256;
      if (valid) {
        picture = words[i];
        valid = OfficeDocument::FormatNumberCode(1, picture, false).has_value();
      }
      continue;
    }
    if (base::EqualsCaseInsensitiveASCII(words[i], "\\h")) continue;
    valid = words[i] == "\\*" && ++i < words.size() && base::EqualsCaseInsensitiveASCII(words[i], "MERGEFORMAT");
  }
  WordPropertyField::Condition::Operand operand;
  if (valid) {
    operand = {std::string(words[1]), true};
    operand.numeric_picture = std::move(picture);
  } else if (!nested.locked && !words.empty() &&
             (base::EqualsCaseInsensitiveASCII(words[0], "PAGE") || base::EqualsCaseInsensitiveASCII(words[0], "NUMPAGES") ||
              base::EqualsCaseInsensitiveASCII(words[0], "SECTION") || base::EqualsCaseInsensitiveASCII(words[0], "SECTIONPAGES"))) {
    using Page = WordPropertyField::Condition::Operand::Page;
    operand.page = base::EqualsCaseInsensitiveASCII(words[0], "PAGE") ? Page::kNumber :
        base::EqualsCaseInsensitiveASCII(words[0], "SECTION") ? Page::kSection :
        base::EqualsCaseInsensitiveASCII(words[0], "SECTIONPAGES") ? Page::kSectionPages : Page::kCount;
    valid = true;
    for (size_t i = 1; valid && i < words.size(); ++i)
      valid = words[i] == "\\*" && ++i < words.size() && FieldNumberSwitch(words[i], operand.format);
  } else if (!nested.locked && !words.empty() && base::EqualsCaseInsensitiveASCII(words[0], "DATE")) {
    auto date = std::make_shared<WordPropertyField>();
    date->clock = WordPropertyField::Clock::kDate;
    date->language = nested.instruction_style ? nested.instruction_style->language : styles.base.language;
    valid = ClockSwitches(*date, words, true);
    if (valid) operand.date = std::move(date);
  } else if (!nested.locked && !words.empty() && (DirectProperty(base::ToUpperASCII(words[0])) ||
             (words.size() >= 2 && (base::EqualsCaseInsensitiveASCII(words[0], "DOCVARIABLE") ||
                                    base::EqualsCaseInsensitiveASCII(words[0], "DOCPROPERTY"))))) {
    if (auto value = FieldPropertyValue(styles, package, words, nested.instruction_style ? nested.instruction_style->language : styles.base.language)) {
      operand = {base::UTF16ToUTF8(*value), false, true};
      valid = true;
    }
  }
  if (valid) parent.condition_refs.emplace(parent.instruction.size(), std::move(operand));
  else parent.unsupported_condition = true;
  parent.instruction += '@';
  nested.emitted = true;
}

void CollectEntryField(Model& model, const WordField& field, Node* end) {
  if (model.page_story || !field.start) return;
  const auto tokens = FieldTokens(field.instruction);
  if (tokens.empty()) return;
  const bool entry = base::EqualsCaseInsensitiveASCII(tokens[0], "XE");
  const bool contents = base::EqualsCaseInsensitiveASCII(tokens[0], "TC");
  if (!entry && !contents && !base::EqualsCaseInsensitiveASCII(tokens[0], "INDEX")) return;
  Node* owner = field.start;
  while (owner && !owner->Is(W, "body") && !owner->Is(W, "txbxContent")) owner = owner->parent;
  if (!owner || !owner->Is(W, "body")) return;
  if (contents) {
    if (tokens.size() < 2 || tokens[1].empty()) return;
    Model::ContentsEntry item{field.start, field.position, std::string(tokens[1]), "C"};
    for (size_t i = 2; i < tokens.size(); ++i) {
      const auto option = base::ToLowerASCII(tokens[i]);
      if (option == "\\n") item.omit_page = true;
      else if (option == "\\f" && i + 1 < tokens.size()) item.type = tokens[++i];
      else if (option == "\\l" && i + 1 < tokens.size()) {
        if (!base::StringToInt(tokens[++i], &item.level) || item.level < 1 || item.level > 9) return;
      } else return;
    }
    Node* paragraph = field.start;
    while (paragraph && !paragraph->Is(W, "p")) paragraph = paragraph->parent;
    if (paragraph) {
      model.doc->contents_entry_positions.push_back(field.position);
      model.contents_entries[paragraph].push_back(std::move(item));
    }
    return;
  }
  if (!entry) {
    auto* separator = field.start->Is(W, "fldSimple") ? field.start.get() : field.separator.get();
    if (field.locked) model.has_locked_index = true;
    else if (!separator) model.unsupported_index = true;
    else model.indexes.push_back({separator, end, field.instruction});
    return;
  }
  if (tokens.size() < 2 || tokens[1].empty()) return;
  bool bold = false, italic = false;
  std::string cross_reference, range_bookmark;
  std::optional<std::string> type;
  for (size_t i = 2; i < tokens.size(); ++i) {
    const auto option = tokens[i];
    if (base::EqualsCaseInsensitiveASCII(option, "\\b")) bold = true;
    else if (base::EqualsCaseInsensitiveASCII(option, "\\i")) italic = true;
    else if (base::EqualsCaseInsensitiveASCII(option, "\\t") && i + 1 < tokens.size())
      cross_reference = tokens[++i];
    else if (base::EqualsCaseInsensitiveASCII(option, "\\r") && i + 1 < tokens.size())
      range_bookmark = tokens[++i];
    else if (base::EqualsCaseInsensitiveASCII(option, "\\f") && i + 1 < tokens.size())
      type = tokens[++i];
    else { model.unsupported_index = true; return; }
  }
  auto levels = base::SplitString(tokens[1], ":", base::KEEP_WHITESPACE, base::SPLIT_WANT_ALL);
  if (levels.size() > 3 || std::ranges::any_of(levels, [](const auto& name) { return name.empty(); })) {
    model.unsupported_index = true;
    return;
  }
  model.index_entry_fields.push_back(field.start);
  model.doc->index_entries.push_back({std::move(levels), field.position, bold, italic, std::move(cross_reference), std::move(range_bookmark), std::move(type)});
}

void SetWordLink(Block& block, Run& run, std::string target, std::string_view tooltip = {}) {
  const auto tip = base::UTF8ToUTF16(tooltip);
  const auto last_tip = block.link_tips.find(static_cast<int>(block.link_targets.size()) - 1);
  if (block.link_targets.empty() || block.link_targets.back() != target ||
      (last_tip == block.link_tips.end() ? !tip.empty() : last_tip->second != tip)) {
    if (!tip.empty()) block.link_tips.emplace(block.link_targets.size(), tip);
    block.link_targets.push_back(std::move(target));
  }
  run.bookmark_link = static_cast<int>(block.link_targets.size() - 1);
}

void AppendFieldInstruction(WordField& field, std::string_view text, bool hidden) {
  const size_t start = field.instruction.size();
  if (start >= 4096) return;
  field.instruction.append(text.substr(0, 4096 - start));
  if (hidden && field.instruction.size() > start)
    field.hidden_instruction.emplace_back(start, field.instruction.size());
}

void ReadFieldButton(WordField& field, bool nested) {
  auto words = FieldTokens(field.instruction);
  if (words.size() > 1 && base::EqualsCaseInsensitiveASCII(words.front(), "GOTOBUTTON")) {
    field.suppress_button = nested;
    field.button_target = words[1];
    unsigned percent;
    if (words[1].ends_with('%') && base::StringToUint(words[1].substr(0, words[1].size() - 1), &percent) && percent <= 100)
      field.button_target = kWordPercentLink + base::NumberToString(percent);
  }
  if (words.size() > 1 && base::EqualsCaseInsensitiveASCII(words.front(), "MACROBUTTON")) {
    field.macro_button = true;
    field.suppress_button = nested;
  }
}

void FinishFieldButton(Model& model, WordField& field, Block& block, Binding& binding, const Run& style, size_t first_run) {
  if ((field.button_target.empty() && !field.macro_button) || field.suppress_button || field.button_displayed || style.hidden) return;
  auto words = FieldTokens(field.instruction);
  // Keep bookmark boundaries within the button's display argument. A producer
  // may surround just the equation number with bookmarks inside the instruction.
  std::vector<size_t> offsets(field.instruction.size() + 1);
  std::string label;
  size_t previous_end = 0, consumed = 0;
  auto advance = [&](size_t end, bool visible) {
    while (consumed < end) {
      offsets[consumed] = label.size();
      if (visible && std::ranges::none_of(field.hidden_instruction, [&](auto span) {
            return consumed >= span.first && consumed < span.second;
          })) label += field.instruction[consumed];
      ++consumed;
    }
  };
  for (size_t i = 2; i < words.size(); ++i) {
    if (words[i].starts_with('\\')) {
      if (!field.macro_button) break;
      if (words[i] == "\\*" || words[i] == "\\#" || words[i] == "\\@") ++i;
      previous_end = 0;
      continue;
    }
    const size_t at = words[i].data() - field.instruction.data();
    const size_t end = at + words[i].size();
    if (std::ranges::any_of(field.hidden_instruction, [&](auto span) { return span.first <= at && end <= span.second; })) continue;
    const bool spaces = previous_end && std::string_view(field.instruction).substr(previous_end, at - previous_end)
        .find_first_not_of(base::kWhitespaceASCII) == std::string::npos;
    if (!label.empty() && !spaces) label += ' ';
    advance(at, spaces);
    advance(end, true);
    previous_end = end;
  }
  advance(field.instruction.size(), false);
  offsets.back() = label.size();
  size_t from = 0;
  auto emit = [&](size_t end) {
    if (end <= from) return;
    Run run = style;
    run.text = base::UTF8ToUTF16(std::string_view(label).substr(from, end - from));
    run.field_content = true;
    if (!field.macro_button) SetWordLink(block, run, field.button_target);
    block.runs.push_back(std::move(run));
    binding.leaves.push_back(field.start.get());
    from = end;
  };
  for (const auto& mark : field.instruction_bookmarks) {
    emit(offsets[mark.offset]);
    auto& marks = mark.start ? model.doc->bookmarks : model.doc->bookmark_ends;
    if (auto it = marks.find(mark.name); it != marks.end())
      it->second.first_run = first_run + block.runs.size();
  }
  emit(label.size());
}

const std::string* ExternalHyperlinkTarget(const Relationships& links, const std::string& id) {
  const auto rel = links.find(id);
  if (rel == links.end() || !rel->second.external) return nullptr;
  const std::string_view type = rel->second.type;
  const auto slash = type.rfind('/');
  return slash != type.npos && type.substr(slash + 1) == "hyperlink" && Namespace(type.substr(0, slash)) == Ns::kOfficeRel ?
      &rel->second.target : nullptr;
}

void SetExternalLink(Block& block, Run& run, const std::string& address, const std::string& anchor, std::string_view tip = {}) {
  if (auto link = ExternalOfficeLink(address, anchor); !link.empty()) SetWordLink(block, run, std::move(link), tip);
}

void ReadCaptionField(const Styles& styles, WordField& field, bool nested) {
  const auto tokens = FieldTokens(field.instruction);
  if (!nested && !tokens.empty() && base::EqualsCaseInsensitiveASCII(tokens.front(), "AUTONUM")) {
    auto parsed = std::make_shared<WordCaptionField>();
    parsed->autonum = true;
    parsed->locked = field.locked;
    for (size_t i = 1; i < tokens.size(); ++i) {
      auto option = base::ToLowerASCII(tokens[i]);
      if (++i == tokens.size()) return;
      if (option == "\\s") parsed->number_suffix = base::UTF8ToUTF16(tokens[i]);
      else if (option != "\\*" || !base::EqualsCaseInsensitiveASCII(tokens[i], "MERGEFORMAT")) return;
    }
    field.caption = std::move(parsed);
    return;
  }
  if (!tokens.empty() && base::EqualsCaseInsensitiveASCII(tokens.front(), "LISTNUM")) {
    if (nested) return;
    auto parsed = std::make_shared<WordCaptionField>();
    parsed->listnum = true;
    parsed->locked = field.locked;
    size_t i = 1;
    if (i < tokens.size() && !tokens[i].starts_with('\\')) {
      parsed->target = base::ToLowerASCII(tokens[i++]);
      if (auto entry = styles.named_lists.find(StyleKey(parsed->target)); entry != styles.named_lists.end())
        parsed->list_definition = entry->second;
      else if (parsed->target != "numberdefault" && parsed->target != "outlinedefault" &&
               parsed->target != "legaldefault") return;
    }
    while (i < tokens.size()) {
      const auto option = base::ToLowerASCII(tokens[i++]);
      if (i == tokens.size()) return;
      int n;
      if (option == "\\*" && base::EqualsCaseInsensitiveASCII(tokens[i], "MERGEFORMAT")) { ++i; continue; }
      if (!base::StringToInt(tokens[i++], &n)) return;
      if (option == "\\l" && n >= 1 && n <= 9) parsed->list_level = n - 1;
      else if (option == "\\s") parsed->reset = n;
      else return;
    }
    field.caption = std::move(parsed);
    return;
  }
  if (tokens.size() < 2 || tokens[1].empty()) return;
  const bool style = base::EqualsCaseInsensitiveASCII(tokens[0], "STYLEREF");
  if (!style && !base::EqualsCaseInsensitiveASCII(tokens[0], "SEQ")) return;
  auto parsed = std::make_shared<WordCaptionField>();
  parsed->locked = field.locked;
  parsed->style_ref = style;
  parsed->target = base::ToLowerASCII(tokens[1]);
  if (style) {
    auto name = StyleKey(tokens[1]);
    if (name.size() == 1 && name[0] >= u'1' && name[0] <= u'9') name = u"heading " + name;
    auto found = styles.paragraph_names.find(name);
    if (found != styles.paragraph_names.end()) parsed->target = found->second;
    else {
      auto character = styles.character_names.find(name);
      if (character == styles.character_names.end()) return;
      parsed->character_style = true;
      parsed->target = character->second;
    }
  }
  bool formatted = false;
  for (size_t j = 2; j < tokens.size(); ++j) {
    const auto option = base::ToLowerASCII(tokens[j]);
    if (option == "\\s" && style) parsed->number_only = true;
    else if (option == "\\l" && style) parsed->last_on_page = true;
    else if (style && (option == "\\n" || option == "\\r" || option == "\\w")) {
      parsed->numbering = option == "\\n" ? WordReferenceNumber::kCurrent :
                          option == "\\r" ? WordReferenceNumber::kRelative : WordReferenceNumber::kFull;
    } else if (option == "\\s" && !style) {
      if (++j == tokens.size() || !base::StringToInt(tokens[j], &parsed->heading) ||
          parsed->heading < 1 || parsed->heading > 9) return;
    } else if (!style && (option == "\\c" || option == "\\n")) {
      parsed->repeat = option == "\\c";
      parsed->reset.reset();
    } else if (!style && option == "\\h") parsed->hide = true;
    else if (!style && option == "\\r") {
      int value;
      if (++j == tokens.size() || !base::StringToInt(tokens[j], &value)) return;
      parsed->reset = value;
    } else if (option == "\\*" && ++j < tokens.size()) {
      if (base::EqualsCaseInsensitiveASCII(tokens[j], "MERGEFORMAT")) continue;
      if (style) return;
      if (tokens[j] == "ROMAN") parsed->format = "upperRoman";
      else if (tokens[j] == "roman") parsed->format = "lowerRoman";
      else if (tokens[j] == "ALPHABETIC") parsed->format = "upperLetter";
      else if (tokens[j] == "alphabetic") parsed->format = "lowerLetter";
      else if (!base::EqualsCaseInsensitiveASCII(tokens[j], "ARABIC")) return;
      formatted = true;
    } else return;
  }
  parsed->hide &= !formatted;
  field.caption = std::move(parsed);
}

void BindCaptionField(const WordField& field, Run& run) {
  run.caption = field.caption;
  run.caption_continuation = field.emitted;
  if (field.caption->style_ref) {
    run.reference_offset = field.caption->cached_length;
    field.caption->cached_length += run.text.size();
  }
  if (!field.locked) {
    run.field_code = field.caption->autonum ? "AUTONUM" : field.caption->listnum ? "LISTNUM" : field.caption->style_ref ? "STYLEREF" : "SEQ";
    run.sequence_result = run.text;
  }
}

Node* Word15Child(Node* properties, std::string_view name) {
  if (properties) for (const auto& child : properties->children)
    if (child->uri == "http://schemas.microsoft.com/office/word/2012/wordml" && child->Local() == name) return child.get();
  return nullptr;
}

Node* FormMapping(Node* properties) {
  auto* binding = First(properties, W, "dataBinding");
  return binding ? binding : Word15Child(properties, "dataBinding");
}

std::string MappingAttribute(Node* binding, std::string_view key) {
  auto value = Val(binding, key);
  if (value.empty() && binding && Namespace(binding->uri) != W) return ExtensionAttribute(binding, binding->uri, key);
  return value;
}

struct RepeatPath {
  const std::set<Node*>& records;
  std::vector<std::string> steps;
  std::string suffix;
  bool relative = false;
};

// Resolve child paths with positional or value predicates and a final element or attribute.
std::optional<Model::FormXmlTarget> ResolveFormMapping(Model& model, Node* binding,
    std::vector<Node*>* elements = nullptr, RepeatPath* repeat = nullptr) {
  if (!binding) return {};
  if (!model.custom_xml_parts) {
    auto& parts = model.custom_xml_parts.emplace();
    for (const auto& [id, rel] : model.links) {
      if (!rel.Is("customXml")) continue;
      Relationships props;
      if (!model.package->ReadLinks(rel.target, props)) continue;
      const auto* metadata = Related(props, "customXmlProps");
      if (!metadata) continue;
      auto* item = model.package->Part(metadata->target);
      if (!item || item->Local() != "datastoreItem") continue;
      for (const auto& attr : item->attrs) {
        if (attr.uri != item->uri || attr.name.substr(attr.name.rfind(':') + 1) != "itemID") continue;
        auto [it, unique] = parts.emplace(base::ToLowerASCII(attr.value), rel.target);
        if (!unique) it->second.clear();
      }
    }
  }
  const auto& parts = *model.custom_xml_parts;
  auto part = parts.find(base::ToLowerASCII(MappingAttribute(binding, "storeItemID")));
  if (part == parts.end() || part->second.empty()) return {};
  auto* root = model.package->Part(part->second);
  if (!root) return {};
  std::map<std::string, std::string, std::less<>> namespaces;
  const auto declarations = MappingAttribute(binding, "prefixMappings");
  std::string_view mappings = base::TrimWhitespaceASCII(declarations, base::TRIM_ALL);
  while (!mappings.empty()) {
    if (!mappings.starts_with("xmlns:")) return {};
    mappings.remove_prefix(6);
    auto eq = mappings.find('=');
    if (eq == mappings.npos) return {};
    const auto prefix = base::TrimWhitespaceASCII(mappings.substr(0, eq), base::TRIM_ALL);
    mappings = base::TrimWhitespaceASCII(mappings.substr(eq + 1), base::TRIM_LEADING);
    if (mappings.empty() || (mappings.front() != '\'' && mappings.front() != '"')) return {};
    auto end = mappings.find(mappings.front(), 1);
    if (end == mappings.npos || !namespaces.emplace(prefix, mappings.substr(1, end - 1)).second) return {};
    mappings = base::TrimWhitespaceASCII(mappings.substr(end + 1), base::TRIM_LEADING);
  }
  const auto xpath = MappingAttribute(binding, "xpath");
  if (!xpath.starts_with('/') || xpath.ends_with('/')) return {};
  auto namespace_uri = [&](std::string_view& name) -> std::optional<std::string_view> {
    if (name.empty()) return {};
    const auto colon = name.find(':');
    if (colon == name.npos) return std::string_view();
    auto ns = namespaces.find(name.substr(0, colon));
    name.remove_prefix(colon + 1);
    if (ns == namespaces.end() || name.empty()) return {};
    return ns->second;
  };
  auto attribute = [](Node* node, std::string_view uri, std::string_view name) -> const Attribute* {
    for (const auto& a : node->attrs) {
      const auto qualified = std::string_view(a.name);
      if (a.uri == uri && qualified.substr(qualified.rfind(':') + 1) == name) return &a;
    }
    return nullptr;
  };
  auto string_value_equals = [](const Node& element, std::string_view literal) {
    // XPath compares the concatenation of all descendant text in document order.
    auto consume = [&](auto& self, const Node& node) -> bool {
      for (const auto& child : node.children) {
        if (child->name.empty()) {
          if (!literal.starts_with(child->text)) return false;
          literal.remove_prefix(child->text.size());
        } else if (!self(self, *child)) return false;
      }
      return true;
    };
    return consume(consume, element) && literal.empty();
  };
  std::vector<Node*> parents;
  std::string_view path(xpath);
  while (!path.empty()) {
    path.remove_prefix(1);
    size_t end = 0;
    char quote = 0;
    for (; end < path.size(); ++end) {
      char c = path[end];
      if (quote) { if (c == quote) quote = 0; }
      else if (c == '\'' || c == '"') quote = c;
      else if (c == '/') break;
    }
    if (quote || !end) return {};
    auto step = path.substr(0, end);
    path.remove_prefix(end);
    if (step.starts_with('@')) {
      if (!path.empty()) return {};
      step.remove_prefix(1);
      auto uri = namespace_uri(step);
      if (!uri) return {};
      for (auto* candidate : parents) if (auto* a = attribute(candidate, *uri, step))
        return Model::FormXmlTarget{candidate, part->second, a->name, a->uri};
      return {};
    }
    struct Predicate {
      size_t position = 0;
      std::string_view key, uri, literal;
      bool attribute = false;
    };
    std::vector<Predicate> predicates;
    auto bracket = step.find('[');
    auto filters = bracket == step.npos ? std::string_view{} : step.substr(bracket);
    step = step.substr(0, bracket);
    while (!filters.empty()) {
      if (filters.front() != '[') return {};
      size_t close = 1;
      char delimiter = 0;
      for (; close < filters.size(); ++close) {
        char c = filters[close];
        if (delimiter) { if (c == delimiter) delimiter = 0; }
        else if (c == '\'' || c == '"') delimiter = c;
        else if (c == ']') break;
      }
      if (close == filters.size()) return {};
      auto expr = base::TrimWhitespaceASCII(filters.substr(1, close - 1), base::TRIM_ALL);
      filters = base::TrimWhitespaceASCII(filters.substr(close + 1), base::TRIM_LEADING);
      auto& predicate = predicates.emplace_back();
      if (auto equal = expr.find('='); equal != expr.npos) {
        predicate.key = base::TrimWhitespaceASCII(expr.substr(0, equal), base::TRIM_ALL);
        predicate.attribute = predicate.key.starts_with('@');
        if (predicate.attribute) predicate.key.remove_prefix(1);
        auto uri = namespace_uri(predicate.key);
        auto literal = base::TrimWhitespaceASCII(expr.substr(equal + 1), base::TRIM_ALL);
        if (!uri || literal.size() < 2 || (literal.front() != '\'' && literal.front() != '"') ||
            literal.find(literal.front(), 1) != literal.size() - 1) return {};
        predicate.uri = *uri;
        predicate.literal = literal.substr(1, literal.size() - 2);
      } else if (!base::StringToSizeT(expr, &predicate.position) || !predicate.position) return {};
    }
    if (repeat) repeat->steps.emplace_back(step);
    const auto uri = namespace_uri(step);
    if (!uri) return {};
    std::vector<size_t> positions(predicates.size());
    auto matches = [&](Node* child, size_t first = 0) {
      if (child->name.empty() || child->uri != *uri || child->Local() != step) return false;
      for (size_t i = first; i < predicates.size(); ++i) {
        const auto& p = predicates[i];
        if (p.position) {
          if (++positions[i] != p.position) return false;
        } else if (p.attribute) {
          auto* a = attribute(child, p.uri, p.key);
          if (!a || a->value != p.literal) return false;
        } else if (!std::ranges::any_of(child->children, [&](const auto& element) {
          return !element->name.empty() && element->Local() == p.key && element->uri == p.uri &&
                 string_value_equals(*element, p.literal);
        })) return false;
      }
      return true;
    };
    if (parents.empty()) {
      if (!matches(root)) return {};
      parents.push_back(root);
    } else {
      std::vector<Node*> next;
      for (auto* parent : parents) {
        std::ranges::fill(positions, 0);
        size_t index = predicates.empty() ? 0 : predicates.front().position;
        if (index && parent->children.size() > 64) {
          auto [group, fresh] = model.indexed_xml_children.try_emplace(parent);
          if (fresh) for (const auto& child : parent->children)
            if (!child->name.empty()) group->second[{child->uri, child->Local()}].push_back(child.get());
          auto siblings = group->second.find({*uri, step});
          if (siblings != group->second.end() && index <= siblings->second.size() &&
              matches(siblings->second[index - 1], 1)) next.push_back(siblings->second[index - 1]);
          continue;
        }
        for (const auto& child : parent->children) {
          if (matches(child.get())) next.push_back(child.get());
          if (index && positions.front() == index) break;
        }
      }
      if (next.empty()) return {};
      parents.swap(next);
    }
    if (repeat && std::ranges::any_of(parents, [&](Node* element) { return repeat->records.contains(element); })) {
      repeat->relative = true;
      repeat->suffix = path;
      return {};
    }
  }
  if (elements) { *elements = std::move(parents); return {}; }
  Node* node = parents.front();
  if (!node || std::ranges::any_of(node->children, [](const auto& c) { return !c->name.empty(); })) return {};
  return Model::FormXmlTarget{node, part->second, {}, {}};
}

bool WritableForm(Model& model, Node* node, Node* resolved_binding = nullptr, bool* content_locked = nullptr) {
  if (!model.bind_form_fields || !model.move_ranges.empty()) return false;
  for (; node; node = node->parent) {
    if (node->Is(W, "body")) return true;
    if (node->Is(W, "sdt")) {
      auto* pr = node->First(W, "sdtPr");
      auto lock = Val(First(pr, W, "lock"));
      if (lock == "sdtContentLocked" || lock == "contentLocked") {
        if (!resolved_binding || !content_locked) return false;
        *content_locked = true;
      }
      if (pr && !model.bound_repeating_sections.contains(node) && std::ranges::any_of(pr->children, [&](const auto& child) { return child->Local() == "dataBinding" && child.get() != resolved_binding; })) return false;
    }
    if (node->Is(W, "ins") || node->Is(W, "del") || node->Is(W, "moveTo") ||
        node->Is(W, "moveFrom") || node->Is(W, "txbxContent")) return false;
  }
  return false;
}

size_t BindForm(Model& model, InlinePicture& object, Node* properties, WordCheckboxValue value) {
  object.checkbox_id = model.doc->checkboxes.size();
  model.doc->checkboxes.push_back({value, value, model.doc->blocks.size(),
      model.doc->word_sections[model.word_section].protected_for_forms, object.form_choices});
  auto name = properties->Is(W, "ffData") ? Val(First(properties, W, "name")) :
      Val(First(properties->parent, W, "alias"));
  if (name.empty() && !properties->Is(W, "ffData")) name = Val(First(properties->parent, W, "tag"));
  model.doc->checkboxes.back().name = base::UTF8ToUTF16(name);
  model.form_bindings.push_back({properties});
  return object.checkbox_id;
}

std::u16string FormPlaceholder(Model& model, Node* properties, std::u16string_view cached = {}) {
  const auto name = Val(First(First(properties, W, "placeholder"), W, "docPart"));
  if (!name.empty()) {
    if (!model.glossary_placeholders) {
      auto& parts = model.glossary_placeholders.emplace();
      Relationships main_links;
      model.package->ReadLinks(model.package->main, main_links);
      const auto* link = Related(main_links, "glossaryDocument");
      auto* root = link ? model.package->Part(link->target) : nullptr;
      if (auto* entries = First(root, W, "docParts")) for (auto* entry : entries->All(W, "docPart")) {
        auto* part_properties = First(entry, W, "docPartPr");
        if (auto* types = First(part_properties, W, "types"); types &&
            std::ranges::none_of(types->All(W, "type"), [](Node* type) { return Val(type) == "bbPlcHdr"; })) continue;
        auto key = Val(First(part_properties, W, "name"));
        auto* body = First(entry, W, "docPartBody");
        if (!body || key.empty()) continue;
        std::u16string text;
        bool paragraph = false;
        auto collect = [&](auto& self, Node* n) -> void {
          if (n->Is(W, "p")) {
            if (paragraph) text += u'\n';
            paragraph = true;
          }
          if (n->Is(W, "t")) text += base::UTF8ToUTF16(n->Value());
          else if (n->Is(W, "tab")) text += u'\t';
          else if (n->Is(W, "br") || n->Is(W, "cr")) text += u'\n';
          else if (IsAlternate(*n)) {
            if (auto* branch = SelectBranch(*n)) self(self, branch);
          } else for (const auto& child : n->children) if (!child->name.empty()) self(self, child.get());
        };
        collect(collect, body);
        if (!text.empty()) parts.try_emplace(std::move(key), std::move(text));
      }
    }
    auto it = model.glossary_placeholders->find(name);
    if (it != model.glossary_placeholders->end() && model.AccountText(it->second.size())) return it->second;
  }
  return name.empty() || cached.empty() ? std::u16string(5, u'\u00a0') : std::u16string(cached);
}

void ReadControlEnd(Node* control, Block& block, const Run& base, const Styles& styles) {
  auto* props = First(First(control, W, "sdtEndPr"), W, "rPr");
  if (!props) return;
  auto& end = block.control_ends.emplace_back(Block::ControlEnd{block.runs.size(), base});
  end.style.text.clear();
  styles.Apply(Val(First(props, W, "rStyle")), end.style, nullptr);
  RunProps(props, false, end.style, styles.theme);
}

bool ReadContentControl(Model& model, Node* control, Block& block, const Run& style, const Styles& styles,
                         Node* paragraph = nullptr) {
  auto* pr = control->First(W, "sdtPr");
  auto* box = Word14Child(pr, "checkbox");
  auto* list = First(pr, W, "dropDownList");
  if (!list) list = First(pr, W, "comboBox");
  auto* date = First(pr, W, "date");
  const auto calendar = Val(First(date, W, "calendar"));
  if (date && !calendar.empty() && calendar != "japan" && calendar != "taiwan" && calendar != "hijri" && calendar != "thai" && calendar != "korea" && !calendar.starts_with("gregorian")) return false;
  auto* plain = First(pr, W, "text");
  const auto multi = Val(plain, "multiLine");
  const bool multiline = !multi.empty() && On(multi);
  const bool text_control = list || date || plain;
  if (!box && !text_control) return false;
  auto* content = control->First(W, "sdtContent");
  if (!content) return false;
  if (paragraph) {
    auto* cell = paragraph->parent.get();
    if (cell && cell->Is(W, "tc") && cell->parent == content) {
      for (const auto& other : content->children)
        if (!other->name.empty() && other.get() != cell) return false;
      content = cell;
    }
    for (const auto& child : content->children)
      if (!child->name.empty() && !child->Is(W, "tcPr") && child.get() != paragraph) return false;
    content = paragraph;
  }
  // Leave controls with nested fields, drawings or tracked revisions in their original form.
  Node* glyph = nullptr;
  std::vector<Node*> leaves;
  for (const auto& child : content->children) {
    if (child->name.empty() || (paragraph && child->Is(W, "pPr"))) continue;
    if (!child->Is(W, "r")) return false;
    for (const auto& leaf : child->children) {
      if (leaf->name.empty() || leaf->Is(W, "rPr")) continue;
      if (text_control) {
        const auto type = Val(leaf.get(), "type");
        const bool soft_break = multiline && (leaf->Is(W, "cr") || (leaf->Is(W, "br") && (type.empty() || type == "textWrapping")));
        if (!leaf->Is(W, "t") && !soft_break) return false;
        leaves.push_back(leaf.get());
      } else if (glyph || (!leaf->Is(W, "t") && !leaf->Is(W, "sym"))) return false;
      if (!glyph) glyph = leaf.get();
    }
  }
  if (!glyph && !text_control) return false;
  Run appearance = style;
  auto* props = glyph ? glyph->parent->First(W, "rPr") : First(pr, W, "rPr");
  styles.Apply(Val(First(props, W, "rStyle")), appearance, nullptr);
  RunProps(props, false, appearance, styles.theme);
  block.editable = false;
  if (appearance.hidden) return true;
  auto choices = std::make_shared<WordFormChoices>();
  choices->size = appearance.size > 0 ? appearance.size : 16;
  auto* mapping = FormMapping(pr);
  auto target = ResolveFormMapping(model, mapping);
  bool refresh_cache = false;
  auto register_mapping = [&](InlinePicture& object) {
    if (!target) return;
    const auto group = model.form_xml_groups.try_emplace({target->element.get(), target->attribute},
                                                         model.form_xml_groups.size()).first->second;
    choices->mapping_group = group;
    model.doc->mapped_forms[group].push_back(object.checkbox_id);
    model.form_bindings.back().mapped = std::move(target);
    if (refresh_cache) {
      for (Node* ancestor = control->parent.get(); ancestor; ancestor = ancestor->parent.get()) {
        if (!model.bound_repeating_sections.contains(ancestor)) continue;
        model.stale_repeat_fields.insert(object.checkbox_id);
        model.doc->refresh_bound_controls = true;
        break;
      }
    }
  };
  if (text_control) {
    choices->content_list = true;
    choices->multiline = multiline;
    auto* temporary = First(pr, W, "temporary");
    const auto lock = Val(First(pr, W, "lock"));
    choices->temporary = plain && temporary && On(Val(temporary)) && lock != "sdtLocked" && lock != "sdtContentLocked";
    choices->dropdown = list != nullptr;
    choices->date_picker = date != nullptr;
    choices->text_input = plain || date || list->Is(W, "comboBox");
    if (date) {
      if (calendar == "thai") choices->calendar = WordFormChoices::Calendar::kThai;
      if (calendar == "korea") choices->calendar = WordFormChoices::Calendar::kKorean;
      if (calendar == "japan") choices->calendar = WordFormChoices::Calendar::kJapanese;
      if (calendar == "hijri") choices->calendar = WordFormChoices::Calendar::kHijri;
      if (calendar == "taiwan") choices->calendar = WordFormChoices::Calendar::kTaiwan;
      choices->input = WordFormChoices::Input::kDate;
      choices->format = Val(First(date, W, "dateFormat"));
      choices->language = Val(First(date, W, "lid"));
    }
    choices->fonts[0] = appearance.family;
    WordCheckboxValue value;
    for (auto* leaf : leaves) {
      value.text += leaf->Is(W, "t") ? base::UTF8ToUTF16(leaf->Value()) : u"\n";
      value.run_ends.push_back(value.text.size());
    }
    const auto saved = Val(list, "lastValue");
    auto* showing = First(pr, W, "showingPlcHdr");
    const bool placeholder = showing && On(Val(showing));
    size_t selected = SIZE_MAX;
    if (date && !placeholder) {
      value.full_date = Val(date, "fullDate");
      value.iso_date = value.full_date.substr(0, 10);
      if (!value.iso_date.empty()) {
        auto displayed = choices->FormatInput(base::UTF8ToUTF16(value.iso_date));
        if (displayed && *displayed != value.text) {
          value.text = *displayed;
          std::ranges::fill(value.run_ends, value.text.size());
        }
      }
    }
    if (list) for (auto* item : list->All(W, "listItem")) {
      auto key = Val(item, "value");
      auto label = Val(item, "displayText");
      auto text = base::UTF8ToUTF16(label.empty() ? key : label);
      if (!placeholder && value.text == text && (selected == SIZE_MAX || (!saved.empty() && key == saved)))
        selected = choices->labels.size();
      choices->item_values.push_back(std::move(key));
      choices->labels.push_back(std::move(text));
    }
    choices->placeholder = FormPlaceholder(model, pr, placeholder ? std::u16string_view(value.text) : std::u16string_view());
    if (placeholder) value.text = choices->placeholder;
    // Retain a placeholder or a producer's custom display without offering it as a list item.
    value.selection = selected == SIZE_MAX ? choices->labels.size() : selected;
    choices->labels.push_back(value.text.empty() ? choices->placeholder : value.text);
    if (placeholder) {
      value.text.clear();
      std::ranges::fill(value.run_ends, 0);
    }
    if (target) {
      choices->date_storage = Val(First(date, W, "storeMappedDataAs"));
      auto mapped = value;
      if (choices->ReadMappedText(target->Value(), mapped)) {
        refresh_cache = mapped.text != value.text || mapped.selection != value.selection || mapped.FullDate() != value.FullDate();
        value = std::move(mapped);
        choices->labels.back() = value.text.empty() ? choices->placeholder : value.text;
      } else target.reset();
    }
    auto& object = block.pictures.emplace_back();
    object.before_run = block.runs.size();
    object.checkbox = false;
    object.form_selection = value.selection;
    object.form_choices = choices;
    object.rule_rgb = appearance.rgb.value_or(0);
    object.description = base::UTF8ToUTF16(Val(First(pr, W, "alias")));
    if (WritableForm(model, control, target ? mapping : nullptr, &choices->content_locked)) {
      BindForm(model, object, date ? date : list ? list : plain, std::move(value));
      register_mapping(object);
      auto& binding = model.form_bindings.back();
      binding.text = std::move(leaves);
      binding.end = content;
    }
    return true;
  }
  for (int checked = 0; checked < 2; ++checked) {
    auto* symbol = Word14Child(box, checked ? "checkedState" : "uncheckedState");
    auto hex = ExtensionAttribute(symbol, kWord14, "val");
    unsigned code = checked ? 0x2612 : 0x2610;
    if (!hex.empty() && (hex.size() != 4 || !base::HexStringToUInt(hex, &code) ||
        code < 32 || (code >= 0xd800 && code <= 0xdfff) || code >= 0xfffe)) return false;
    choices->labels.emplace_back(1, static_cast<char16_t>(code));
    auto font = ExtensionAttribute(symbol, kWord14, "font");
    choices->fonts[checked] = font.empty() ? "MS Gothic" : font;
  }
  WordCheckboxValue value;
  auto* state = Word14Child(box, "checked");
  value.checked = state && On(ExtensionAttribute(state, kWord14, "val"));
  choices->checkbox_control = true;
  const bool cached_check = value.value();
  if (target && !choices->ReadMappedText(target->Value(), value)) target.reset();
  refresh_cache = cached_check != value.value();
  auto& object = block.pictures.emplace_back();
  object.before_run = block.runs.size();
  object.checkbox = value.value();
  object.form_selection = value.value();
  object.form_choices = choices;
  object.rule_rgb = appearance.rgb.value_or(0);
  object.description = base::UTF8ToUTF16(Val(First(pr, W, "alias")));
  if (WritableForm(model, control, target ? mapping : nullptr, &choices->content_locked)) {
    BindForm(model, object, box, value);
    register_mapping(object);
    model.form_bindings.back().text.push_back(glyph);
  }
  return true;
}

void EmitCheckbox(Model& model, WordField& field, Block& block, const Run& style) {
  if (field.checkbox_emitted) return;
  const auto words = FieldTokens(field.instruction);
  if (words.empty()) return;
  const bool dropdown = base::EqualsCaseInsensitiveASCII(words.front(), "FORMDROPDOWN");
  const bool text_input = base::EqualsCaseInsensitiveASCII(words.front(), "FORMTEXT");
  if (!dropdown && !text_input && !base::EqualsCaseInsensitiveASCII(words.front(), "FORMCHECKBOX")) return;
  auto* data = First(field.start, W, "ffData");
  auto* box = First(data, W, dropdown ? "ddList" : text_input ? "textInput" : "checkBox");
  if (!box) return;
  WordCheckboxValue value;
  auto* enabled = First(data, W, "enabled");
  value.enabled = !enabled || On(Val(enabled));
  std::shared_ptr<WordFormChoices> choices;
  if (text_input) {
    const auto type = Val(First(box, W, "type"));
    const auto format = Val(First(box, W, "format"));
    if (!type.empty() && type != "regular" && type != "date" && type != "number") return;
    choices = std::make_shared<WordFormChoices>();
    if (type == "number") choices->input = WordFormChoices::Input::kNumber;
    else if (type == "date") choices->input = WordFormChoices::Input::kDate;
    else if (base::EqualsCaseInsensitiveASCII(format, "uppercase")) choices->input = WordFormChoices::Input::kUpper;
    else if (base::EqualsCaseInsensitiveASCII(format, "lowercase")) choices->input = WordFormChoices::Input::kLower;
    else if (base::EqualsCaseInsensitiveASCII(format, "first capital")) choices->input = WordFormChoices::Input::kFirstCapital;
    else if (base::EqualsCaseInsensitiveASCII(format, "title case")) choices->input = WordFormChoices::Input::kTitle;
    else if (!format.empty()) return;
    choices->format = format;
    choices->language = style.language;
    choices->text_input = true;
    choices->size = style.size > 0 ? style.size : 16;
    choices->fonts[0] = style.family;
    size_t limit;
    if (base::StringToSizeT(Val(First(box, W, "maxLength")), &limit)) choices->max_length = limit;
    value.text = base::UTF8ToUTF16(Val(First(box, W, "default")));
    choices->labels.push_back(value.text);
    field.text_input = choices;
  } else if (dropdown) {
    choices = std::make_shared<WordFormChoices>();
    choices->dropdown = true;
    choices->size = style.size > 0 ? style.size : 16;
    choices->fonts[0] = style.family;
    for (auto* entry : box->All(W, "listEntry")) choices->labels.push_back(base::UTF8ToUTF16(Val(entry)));
    if (choices->labels.empty()) return;
    for (const char* tag : {"default", "result"}) {
      size_t index;
      if (base::StringToSizeT(Val(box->First(W, tag)), &index) && index < choices->labels.size()) value.selection = index;
    }
  } else {
    if (auto* initial = First(box, W, "default")) value.default_checked = On(Val(initial));
    if (auto* checked = First(box, W, "checked")) value.checked = On(Val(checked));
  }
  field.checkbox_emitted = true;
  block.editable = false;
  if (style.hidden) return;
  auto& object = block.pictures.emplace_back();
  object.checkbox = value.value();
  object.form_shading = model.doc->shade_word_forms;
  object.form_choices = choices;
  object.form_selection = value.selection;
  if (!field.locked && WritableForm(model, field.start)) {
    size_t id = BindForm(model, object, data, value);
    auto direct_text = [&](const char* tag) {
      auto* entry = First(data, W, tag);
      const auto type = Val(entry, "type");
      return type.empty() || type == "text" ? base::UTF8ToUTF16(Val(entry)) : std::u16string();
    };
    model.doc->checkboxes[id].help_text = direct_text("helpText");
    model.doc->checkboxes[id].status_text = direct_text("statusText");
    auto* calculate = First(data, W, "calcOnExit");
    model.doc->checkboxes[id].calculate_on_exit = calculate && On(Val(calculate));
    auto name = Val(First(data, W, "name"));
    if (!name.empty()) model.doc->form_bookmarks.emplace(base::ToLowerASCII(name), id);
    if (dropdown || text_input) field.form_result_id = id;
  }
  object.description = base::UTF8ToUTF16(Val(First(data, W, "name")));
  object.before_run = block.runs.size();
  auto* automatic = First(box, W, "sizeAuto");
  const int inherited_size = !dropdown && !text_input && field.field_character_size > 0 ? field.field_character_size : style.size;
  const int fallback = inherited_size > 0 ? inherited_size : 16;
  const int side = automatic && On(Val(automatic)) ? fallback :
      Units(Val(First(box, W, "size")), 1.5, fallback, 1, 512);
  object.size = gfx::Size(side, side);
  object.rule_rgb = style.rgb.value_or(0);
}

void FinishFormText(Model& model, WordField& field) {
  if (!field.text_input || field.form_result_id == SIZE_MAX) return;
  auto& form = model.doc->checkboxes[field.form_result_id];
  form.original.text = form.current.text = field.text_input->labels.front();
  size_t end = 0;
  for (auto* leaf : model.form_bindings[field.form_result_id].text) {
    end += base::UTF8ToUTF16(leaf->Value()).size();
    form.current.run_ends.push_back(end);
  }
  form.original.run_ends = form.current.run_ends;
}

std::optional<CellAddress> WordTableAddress(std::string_view token) {
  if (auto cell = CellAddress::Parse(token)) return cell;
  if (!token.starts_with('R')) return {};
  const auto c = token.find('C', 1);
  if (c == token.npos || c == 1 || c + 1 == token.size() ||
      token.substr(1, c - 1).find_first_not_of("0123456789") != token.npos ||
      token.substr(c + 1).find_first_not_of("0123456789") != token.npos) return {};
  int row, column;
  if (!base::StringToInt(token.substr(1, c - 1), &row) ||
      !base::StringToInt(token.substr(c + 1), &column) ||
      row < 1 || row > 1048576 || column < 1 || column > 16384) return {};
  return CellAddress{row, column - 1};
}

std::optional<CellRange> WordTableRange(std::string_view token) {
  const auto colon = token.find(':');
  auto first = WordTableAddress(token.substr(0, colon));
  auto last = colon == token.npos ? first : WordTableAddress(token.substr(colon + 1));
  if (!first || !last) return {};
  CellRange result{*first, *last};
  return result.IsValid() ? std::optional(result) : std::nullopt;
}

std::optional<size_t> ReadWordTableExpression(std::string_view input, const WordFieldLocale& locale,
    const OfficeDocument& doc, WordTableAggregate& formula, unsigned depth) {
  if (input.empty() || depth > 64 || formula.expressions.size() >= 1024) return {};
  WordTableAggregate::Expression tokens;
  std::string syntax;
  while (!input.empty()) {
    if (tokens.size() >= 1024) return {};
    if (base::IsAsciiAlpha(input.front()) || input.front() == '_' || static_cast<unsigned char>(input.front()) >= 128) {
      size_t end = 1;
      while (end < input.size() && (base::IsAsciiAlpha(input[end]) || base::IsAsciiDigit(input[end]) ||
             input[end] == '_' || static_cast<unsigned char>(input[end]) >= 128)) ++end;
      const auto word = input.substr(0, end);
      input.remove_prefix(end);
      if (!input.starts_with('(')) {
        auto cell = WordTableAddress(word);
        tokens.emplace_back(WordTableAggregate::Operand{cell, cell ? std::string() : std::string(word)});
      } else if (word == "DEFINED") {
        size_t end_arg = 1;
        int nesting = 1;
        for (; end_arg < input.size(); ++end_arg) {
          if (input[end_arg] == '(') ++nesting;
          if (input[end_arg] == ')' && !--nesting) break;
        }
        if (end_arg == input.size()) return {};
        auto argument = ReadWordTableExpression(input.substr(1, end_arg - 1), locale, doc, formula, depth + 1);
        if (!argument) return {};
        tokens.emplace_back(WordTableAggregate::Defined{*argument});
        input.remove_prefix(end_arg + 1);
      } else if (word == "ABS" || word == "INT" || word == "MOD" || word == "SIGN" ||
                 word == "ROUND" || word == "IF" || word == "AND" || word == "OR" || word == "NOT") {
        syntax += word;
        tokens.emplace_back(std::string(word));
        continue;
      } else {
        WordTableInputs group;
        if (word == "COUNT") group.kind = WordTableInputs::kCount;
        else if (word == "AVERAGE") group.kind = WordTableInputs::kAverage;
        else if (word == "MIN") group.kind = WordTableInputs::kMin;
        else if (word == "MAX") group.kind = WordTableInputs::kMax;
        else if (word == "PRODUCT") group.kind = WordTableInputs::kProduct;
        else if (word != "SUM") return {};
        input.remove_prefix(1);
        for (;;) {
          size_t length = 0;
          unsigned nesting = 0;
          for (; length < input.size(); ++length) {
            if (!nesting && (input[length] == ')' || input.substr(length).starts_with(locale.separator))) break;
            if (input[length] == '(') ++nesting;
            else if (input[length] == ')') --nesting;
          }
          if (length == input.size() || !length) return {};
          const auto term = input.substr(0, length);
          constexpr std::array<std::string_view, 4> directions = {"LEFT", "RIGHT", "ABOVE", "BELOW"};
          const auto d = std::ranges::find(directions, term);
          if (d != directions.end()) group.directions.push_back(d - directions.begin());
          else if (!term.empty() && (term.front() == 'R' || term.front() == 'C') &&
                   term.substr(1).find_first_not_of("0123456789") == term.npos) {
            int number = 0;
            const bool row = term.front() == 'R';
            if (term.size() > 1 && (!base::StringToInt(term.substr(1), &number) ||
                number < 1 || number > (row ? 1048576 : 16384))) return {};
            group.axes.emplace_back(row, number);
          } else if (auto range = WordTableRange(term)) group.ranges.push_back(*range);
          else if (auto literal = locale.Parse(term)) group.literals.push_back(*literal);
          else if (auto child = ReadWordTableExpression(term, locale, doc, formula, depth + 1)) group.computed.push_back(*child);
          else return {};
          input.remove_prefix(length);
          if (input.front() == ')') { input.remove_prefix(1); break; }
          input.remove_prefix(locale.separator.size());
        }
        tokens.emplace_back(formula.groups.size());
        formula.groups.push_back(std::move(group));
      }
      syntax += "(1)";
    } else {
      char symbol = input.front();
      if (input.starts_with(locale.decimal)) { symbol = '.'; input.remove_prefix(locale.decimal.size()); }
      else if (input.starts_with(locale.separator)) { symbol = ','; input.remove_prefix(locale.separator.size()); }
      else {
        if (!base::IsAsciiDigit(symbol) && !std::string_view("()+-*/^=<>").contains(symbol)) return {};
        input.remove_prefix(1);
      }
      syntax += symbol;
      if (!tokens.empty() && std::holds_alternative<std::string>(tokens.back()))
        std::get<std::string>(tokens.back()) += symbol;
      else tokens.emplace_back(std::string(1, symbol));
    }
  }
  if (!ParseCellArithmetic(syntax, doc, 0, true)) return {};
  formula.expressions.push_back(std::move(tokens));
  return formula.expressions.size() - 1;
}

void ApplyField(WordField& field, Run& run, Block& block, const Styles& styles, Model& model) {
  auto& package = *model.package;
  if (!field.result) return;
  run.field_marked_dirty = field.dirty;
  if (field.caption) {
    BindCaptionField(field, run);
    field.emitted = true;
    return;
  }
  const auto tokens = FieldTokens(field.instruction);
  if (!tokens.empty() && base::EqualsCaseInsensitiveASCII(tokens.front(), "HYPERLINK")) {
    std::string address, anchor;
    std::string_view tip;
    for (size_t j = 1; j < tokens.size(); ++j) {
      if (base::EqualsCaseInsensitiveASCII(tokens[j], "\\l") && j + 1 < tokens.size()) anchor = tokens[++j];
      else if (base::EqualsCaseInsensitiveASCII(tokens[j], "\\o") && j + 1 < tokens.size()) tip = tokens[++j];
      else if (base::EqualsCaseInsensitiveASCII(tokens[j], "\\t") && j + 1 < tokens.size()) ++j;
      else if (!tokens[j].starts_with('\\') && address.empty()) address = tokens[j];
    }
    if (!address.empty()) SetExternalLink(block, run, address, anchor, tip);
    else if (!anchor.empty()) SetWordLink(block, run, std::move(anchor), tip);
    return;
  }
  if (field.locked) return;
  const auto& words = tokens;
  if (words.empty()) return;
  if (base::EqualsCaseInsensitiveASCII(words.front(), "SET") && !field.nested &&
      (words.size() == 3 || (words.size() == 5 && words[3] == "\\*" &&
                              base::EqualsCaseInsensitiveASCII(words[4], "MERGEFORMAT"))) && !words[1].empty()) {
    run.field_code = field.emitted ? "continuation" : "SET";
    run.sequence_result = std::u16string();
    if (!field.emitted) {
      run.field_target = base::ToLowerASCII(words[1]);
      run.set_bookmark_value = std::make_shared<const std::u16string>(base::UTF8ToUTF16(words[2]));
    }
    field.emitted = true;
    return;
  }
  if (words.front().starts_with('=')) {
    std::string formula;
    size_t j = 0;
    while (j < words.size() && !words[j].starts_with('\\')) formula += base::ToUpperASCII(words[j++]);
    if (!styles.formula_locale) styles.formula_locale.emplace();
    const auto& locale = *styles.formula_locale;
    auto aggregate = std::make_shared<WordTableAggregate>();
    if (formula.size() > 32768 || !ReadWordTableExpression(std::string_view(formula).substr(1),
            locale, *model.doc, *aggregate, 0)) return;
    std::string picture;
    while (j < words.size()) {
      const auto key = words[j++];
      if (j == words.size()) return;
      if (key == "\\#") picture = words[j++];
      else if (key == "\\*" && base::EqualsCaseInsensitiveASCII(words[j++], "MERGEFORMAT")) continue;
      else return;
    }
    run.field_code = field.emitted ? "AGGREGATE_CONTINUATION" : formula;
    if (!field.emitted) run.table_aggregate = std::move(aggregate);
    run.table_number_format = std::move(picture);
    run.sequence_result = run.text;
    field.emitted = true;
    return;
  }
  auto code = base::ToUpperASCII(words.front());
  Node* form_clock = nullptr;
  if (code == "FORMTEXT") {
    form_clock = First(First(field.start, W, "ffData"), W, "textInput");
    auto type = Val(First(form_clock, W, "type"));
    if (type == "calculated") {
      if (!field.property) {
        auto formula = base::ToUpperASCII(Val(First(form_clock, W, "default")));
        if (formula.size() > 32768) return;
        std::erase_if(formula, [](char ch) { return base::IsAsciiWhitespace(ch); });
        std::string_view expression(formula);
        if (expression.starts_with('=')) expression.remove_prefix(1);
        if (!styles.formula_locale) styles.formula_locale.emplace();
        auto calculation = std::make_shared<WordTableAggregate>();
        if (!ReadWordTableExpression(expression, *styles.formula_locale, *model.doc, *calculation, 0)) return;
        field.property = std::make_shared<WordPropertyField>();
        field.property->form_calculation = std::move(calculation);
        field.property->calculated_form_name = base::ToLowerASCII(Val(First(First(field.start, W, "ffData"), W, "name")));
        model.doc->has_calculated_forms = true;
        field.property->picture = Val(First(form_clock, W, "format"));
      }
      block.editable = false;
    } else {
      if (type != "currentDate" && type != "currentTime") return;
      code = type == "currentDate" ? "DATE" : "TIME";
    }
  }
  const bool metadata = code == "CREATEDATE" || code == "SAVEDATE" || code == "PRINTDATE";
  const bool clock = code == "DATE" || code == "TIME" || metadata;
  const bool compare = code == "COMPARE";
  if (code == "FORMTEXT" || compare || code == "IF" || DirectProperty(code) || code == "NUMWORDS" || code == "NUMCHARS" || code == "SYMBOL" || code == "FILENAME" || clock || ((code == "DOCPROPERTY" || code == "DOCVARIABLE") && words.size() >= 2)) {
    if (!field.property && (compare || code == "IF")) {
      size_t arguments = words.size();
      if (arguments >= 2 && words[arguments-2] == "\\*" && base::EqualsCaseInsensitiveASCII(words.back(), "MERGEFORMAT"))
        arguments -= 2;
      if (field.unsupported_condition || (compare ? arguments != 4 : arguments != 5 && arguments != 6)) return;
      constexpr std::array<std::string_view, 6> operators = {"=", "<>", "<", "<=", ">", ">="};
      if (std::ranges::find(operators, words[2]) == operators.end()) return;
      WordPropertyField::Condition condition;
      size_t used = 0;
      auto operand = [&](std::string_view token) -> WordPropertyField::Condition::Operand {
        const auto ref = field.condition_refs.find(token.data() - field.instruction.data());
        if (token == "@" && ref != field.condition_refs.end()) { ++used; return ref->second; }
        const size_t start = token.data() - field.instruction.data();
        return {std::string(token), false, start && field.instruction[start-1] == '"'};
      };
      condition.left = operand(words[1]);
      condition.right = operand(words[3]);
      if (used != field.condition_refs.size()) return;
      condition.comparison = words[2];
      condition.yes = compare ? u"1" : base::UTF8ToUTF16(words[4]);
      if (compare) condition.no = u"0";
      else if (arguments == 6) condition.no = base::UTF8ToUTF16(words[5]);
      field.property = std::make_shared<WordPropertyField>();
      field.property->condition = std::move(condition);
    } else if (!field.property && code == "FILENAME") {
      auto mode = WordPropertyField::FileName::kName;
      for (size_t i = 1; i < words.size(); ++i) {
        if (base::EqualsCaseInsensitiveASCII(words[i], "\\p")) mode = WordPropertyField::FileName::kPath;
        else if (words[i] == "\\*" && i + 1 < words.size() &&
                 base::EqualsCaseInsensitiveASCII(words[i+1], "MERGEFORMAT")) ++i;
        else return;
      }
      field.property = std::make_shared<WordPropertyField>();
      field.property->file_name = mode;
      model.doc->has_file_name_field = true;
    } else if (code == "SYMBOL") {
      if (words.size() < 2) return;
      std::string_view number = words[1];
      unsigned value;
      const bool hex = base::StartsWith(number, "0x", base::CompareCase::INSENSITIVE_ASCII);
      if (!(hex ? base::HexStringToUInt(number.substr(2), &value) : base::StringToUint(number, &value))) return;
      std::string font;
      double points = 0;
      bool unicode = false, japanese = false;
      for (size_t i = 2; i < words.size(); ++i) {
        auto option = base::ToLowerASCII(words[i]);
        if (option == "\\u") unicode = true;
        else if (option == "\\a") unicode = false;
        else if (option == "\\j") japanese = true;
        else if (option == "\\f" && i + 1 < words.size()) font = words[++i];
        else if (option == "\\s" && i + 1 < words.size()) {
          if (!base::StringToDouble(words[++i], &points) || !std::isfinite(points) || points <= 0 || points > 1638) return;
        } else if (option == "\\*" && i + 1 < words.size() && base::EqualsCaseInsensitiveASCII(words[i+1], "MERGEFORMAT")) ++i;
        else return;
      }
      if (!field.property) {
        std::u16string glyph;
        if (field.nested) {
          glyph.clear();
        } else if (unicode) {
          const char16_t ch = value & 0xffff;
          if (ch < 0xd800 || ch > 0xdfff) glyph.push_back(ch);
        } else if (!font.empty() && !japanese && value <= 255 &&
                   (base::EqualsCaseInsensitiveASCII(font, "Symbol") || base::StartsWith(font, "Wingdings", base::CompareCase::INSENSITIVE_ASCII) ||
                    base::EqualsCaseInsensitiveASCII(font, "Webdings"))) glyph.push_back(0xf000 + value);
        else {
          if (value > (japanese ? 65535u : 255u)) return;
          std::string bytes;
          if (value > 255) bytes.push_back(static_cast<char>(value >> 8));
          bytes.push_back(static_cast<char>(value));
          if (!base::CodepageToUTF16(bytes, japanese ? "windows-932" : "windows-1252",
                                     base::OnStringConversionError::FAIL, &glyph)) return;
        }
        field.property = std::make_shared<WordPropertyField>();
        field.property->value = std::make_shared<const std::u16string>(std::move(glyph));
      }
      if (!font.empty()) run.symbol_font = run.family = font;
      if (points) {
        run.half_points = run.complex_half_points = std::max(1, base::ClampRound(points * 2));
        run.size = std::max(1, base::ClampRound(points * 96 / 72));
      }
    } else if (!field.property && (code == "NUMWORDS" || code == "NUMCHARS")) {
      if (words.size() != 1 && !(words.size() == 3 && words[1] == "\\*" &&
          (base::EqualsCaseInsensitiveASCII(words[2], "MERGEFORMAT") || base::EqualsCaseInsensitiveASCII(words[2], "Arabic")))) return;
      field.property = std::make_shared<WordPropertyField>();
      field.property->word_count = code == "NUMWORDS";
      field.property->character_count = code == "NUMCHARS";
    } else if (!field.property && clock) {
      auto result = std::make_shared<WordPropertyField>();
      result->clock = code == "DATE" ? WordPropertyField::Clock::kDate : WordPropertyField::Clock::kTime;
      if (metadata) {
        if (!styles.properties) styles.properties = ReadWordProperties(package, styles.core_dates, styles.core_fields);
        auto it = styles.core_dates.find(code == "PRINTDATE" ? "lastPrinted" : code == "CREATEDATE" ? "created" : "modified");
        if (it != styles.core_dates.end()) result->metadata_time = it->second;
        result->clock = code == "PRINTDATE" ? WordPropertyField::Clock::kPrinted : code == "CREATEDATE" ? WordPropertyField::Clock::kCreated : WordPropertyField::Clock::kSaved;
      }
      if (form_clock) {
        result->form_clock = true;
        result->picture = Val(First(form_clock, W, "format"));
        block.editable = false;
      }
      const auto& field_style = field.instruction_style ? *field.instruction_style : run;
      result->language = field_style.language.empty() ? run.language : field_style.language;
      if (form_clock && (field_style.rtl || run.rtl)) {
        const auto& bidi = field_style.bidi_language.empty() ? run.bidi_language : field_style.bidi_language;
        if (!bidi.empty()) result->language = bidi;
      }
      if (form_clock && result->language.empty())
        result->language = field_style.east_asian_language.empty() ? run.east_asian_language : field_style.east_asian_language;
      if (!ClockSwitches(*result, words, metadata || code == "DATE")) return;
      field.property = std::move(result);
    } else if (!field.property) {
      auto value = FieldPropertyValue(styles, package, words, field.instruction_style ? field.instruction_style->language : run.language);
      if (!value) return;
      field.property = std::make_shared<WordPropertyField>();
      field.property->value = std::move(value);
      field.property->revision_number = code == "REVNUM" ||
          (code == "DOCPROPERTY" && base::EqualsCaseInsensitiveASCII(words[1], "RevisionNumber"));
    }
    run.property_result = field.property;
    run.reference_offset = field.property->cached_length;
    field.property->cached_length += run.text.size();
    run.field_code = field.emitted ? "continuation" : code;
    run.sequence_result = run.text;
    field.emitted = true;
    return;
  }
  if (code != "PAGE" && code != "NUMPAGES" && code != "SECTIONPAGES" && code != "SECTION" && code != "PAGEREF" && code != "REF" && code != "NOTEREF") return;
  const bool note_ref = code == "NOTEREF";
  const bool reference = code == "PAGEREF" || code == "REF" || note_ref;
  if (reference && words.size() < 2) return;
  bool hyperlink = false, char_format = false, relative_page = false;
  std::string numeric_picture;
  for (size_t i = reference ? 2 : 1; i < words.size(); ++i) {
    if (reference && base::EqualsCaseInsensitiveASCII(words[i], "\\h")) {
      hyperlink = true;
      continue;
    }
    if (reference && base::EqualsCaseInsensitiveASCII(words[i], "\\p")) {
      relative_page = true;
      continue;
    }
    if (note_ref && base::EqualsCaseInsensitiveASCII(words[i], "\\f")) {
      run.baseline = Run::Baseline::kSuperscript;
      continue;
    }
    if (code == "REF") {
      const auto flag = base::ToLowerASCII(words[i]);
      if (flag == "\\#") {
        if (++i == words.size() || !numeric_picture.empty() || words[i].empty() || words[i].size() > 256) return;
        numeric_picture = words[i];
        continue;
      }
      if (flag == "\\!") continue;  // The source field controls when its own result is updated.
      if (flag == "\\n" || flag == "\\r" || flag == "\\w") {
        run.reference_number = flag == "\\n" ? Run::ReferenceNumber::kCurrent :
                               flag == "\\r" ? Run::ReferenceNumber::kRelative : Run::ReferenceNumber::kFull;
        continue;
      }
    }
    if (words[i] == "\\#" && (code == "PAGE" || code == "NUMPAGES" || code == "SECTIONPAGES")) {
      if (++i == words.size() || !run.page_number_picture.empty() || words[i].empty() || words[i].size() > 256) return;
      run.page_number_picture = words[i];
      continue;
    }
    if (words[i] != "\\*" || ++i == words.size()) return;
    if (code == "REF" && base::EqualsCaseInsensitiveASCII(words[i], "CHARFORMAT")) char_format = true;
    else if (!FieldNumberSwitch(words[i], run.field_number)) return;
  }
  if (code == "SECTION") run.section_field = Run::SectionField::kNumber;
  if (code == "SECTIONPAGES") run.section_field = Run::SectionField::kPages;
  run.dirty_page_field = field.dirty && (code == "PAGE" || code == "NUMPAGES" || run.section_field != Run::SectionField::kNone);
  if (code == "REF" || note_ref) {
    run.note_reference = note_ref;
    if (char_format && field.instruction_style) {
      auto text = std::move(run.text);
      const int link = run.bookmark_link;
      const auto number = run.reference_number;
      const auto number_format = run.field_number;
      run = *field.instruction_style;
      run.text = std::move(text);
      run.bookmark_link = link;
      run.reference_number = number;
      run.field_number = number_format;
      run.field_content = true;
      run.ref_char_format = true;
    }
    run.table_number_format = std::move(numeric_picture);
    if (!field.reference_length) field.reference_length = std::make_shared<size_t>(0);
    run.text_reference = field.reference_length;
    run.reference_offset = *field.reference_length;
    *field.reference_length += run.text.size();
  }
  if (relative_page) run.relative_page_source = {field.position.block, field.position.first_run};
  run.field_code = field.emitted ? "continuation" : code;
  if (reference) {
    auto target = words[1];
    if (target.size() >= 2 && target.front() == '"' && target.back() == '"')
      target = target.substr(1, target.size() - 2);
    run.field_target = std::string(target);
    if (hyperlink && run.bookmark_link < 0 && !target.empty())
      SetWordLink(block, run, std::string(target));
  }
  field.emitted = true;
}

void AddMissingFieldResult(Model& model, WordField& field, Node* anchor, Block& block, Binding& binding, const Run& style, const Styles& styles) {
  if (field.emitted || style.hidden) return;
  Run run = style;
  run.text.clear();
  run.missing_field_separator = !field.result;
  run.field_marked_dirty = field.dirty;
  if (field.caption) {
    BindCaptionField(field, run);
  } else {
    const auto words = FieldTokens(field.instruction);
    if (field.locked || words.empty()) return;
    const auto code = base::ToUpperASCII(words.front());
    if (!code.starts_with('=') && code != "PAGE" && code != "NUMPAGES" && code != "SECTION" &&
        code != "SET" && code != "IF" && code != "COMPARE" && code != "NUMWORDS" && code != "NUMCHARS" && code != "SYMBOL" && code != "FILENAME" && code != "FORMTEXT" && !DirectProperty(code) && code != "DOCVARIABLE" && code != "DOCPROPERTY" && code != "DATE" && code != "TIME" && code != "CREATEDATE" && code != "SAVEDATE" && code != "PRINTDATE" && code != "SECTIONPAGES" && code != "REF" && code != "PAGEREF" && code != "NOTEREF") return;
    const bool had_separator = std::exchange(field.result, true);
    ApplyField(field, run, block, styles, model);
    field.result = had_separator;
    if (run.field_code.empty()) return;
  }
  run.field_content = true;
  if (model.page_story && !field.locked && !run.field_code.empty())
    model.story_section_fields.emplace(anchor, field.start.get());
  block.runs.push_back(std::move(run));
  binding.leaves.push_back(anchor);
  block.editable = false;
}

bool MoveBoundary(Model& model, Node* node) {
  const auto tag = node->Local();
  if (tag != "moveFromRangeStart" && tag != "moveFromRangeEnd" &&
      tag != "moveToRangeStart" && tag != "moveToRangeEnd") return false;
  auto key = std::make_pair(tag.starts_with("moveTo"), Val(node, "id"));
  model.doc->reliable_page_fields = false;
  if (tag.ends_with("Start")) model.move_ranges.insert(std::move(key));
  else model.move_ranges.erase(key);
  return true;
}

std::string MathRunFamily(Node* properties) {
  auto* fonts = First(properties, W, "rFonts");
  auto name = Val(fonts, "ascii");
  return name.empty() ? Val(fonts, "hAnsi") : name;
}

bool ReadMatrixCell(Node* entry, WordMatrix::Cell& cell, std::u16string& description, const Styles& styles);

bool ReadScript(Node* node, WordMatrix::Term& term, std::u16string& description, const Styles& styles) {
  constexpr auto math = Ns::kMath;
  const bool before = node->Is(math, "sPre");
  term.kind = before ? WordMatrix::Term::kPreScript : WordMatrix::Term::kScript;
  if (!before && !ReadMatrixCell(node->First(math, "e"), term.base, description, styles)) return false;
  for (bool upper : {false, true}) {
    if (node->Is(math, upper ? "sSub" : "sSup")) continue;
    description += upper ? u"^(" : u"_(";
    if (!ReadMatrixCell(node->First(math, upper ? "sup" : "sub"), upper ? term.sup : term.sub, description, styles)) return false;
    description += u')';
  }
  return !before || ReadMatrixCell(node->First(math, "e"), term.base, description, styles);
}

bool IsMathScript(Node* node) {
  return node->Is(Ns::kMath, "sSup") || node->Is(Ns::kMath, "sSub") || node->Is(Ns::kMath, "sSubSup") || node->Is(Ns::kMath, "sPre");
}

bool ReadFraction(Node* node, WordMatrix::Term& term, std::u16string& description, const Styles& styles) {
  constexpr auto math = Ns::kMath;
  auto type = Attr(First(First(node, math, "fPr"), math, "type"), "val", math);
  if (type.empty() || type == "bar") term.kind = WordMatrix::Term::kBar;
  else if (type == "noBar") term.kind = WordMatrix::Term::kNoBar;
  else if (type == "lin") term.kind = WordMatrix::Term::kLinear;
  else if (type == "skw") term.kind = WordMatrix::Term::kSkewed;
  else return false;
  if (styles.small_fractions && (term.kind == WordMatrix::Term::kBar || term.kind == WordMatrix::Term::kNoBar)) {
    bool nested = false;
    for (auto* owner = node->parent.get(); owner; owner = owner->parent.get()) {
      if (owner->Is(W, "p")) break;
      if (owner->Is(math, "f")) {
        const auto outer = Attr(First(First(owner, math, "fPr"), math, "type"), "val", math);
        nested |= outer.empty() || outer == "bar" || outer == "noBar" || outer == "skw";
      }
      if (owner->Is(math, "oMathPara")) { term.small_fraction = nested; break; }
    }
  }
  description += u'(';
  if (!ReadMatrixCell(node->First(math, "num"), term.numerator, description, styles)) return false;
  description += u")/(";
  if (!ReadMatrixCell(node->First(math, "den"), term.denominator, description, styles)) return false;
  description += u')';
  return true;
}

void ReadMathBreak(Node* properties, WordMatrix::Term& term) {
  if (auto* brk = First(properties, Ns::kMath, "brk")) {
    term.manual_break = true;
    unsigned index;
    if (base::StringToUint(brk->Attr("alnAt", Ns::kMath), &index) && index <= 255)
      term.break_alignment = index;
  }
}

bool TryReadMathObject(Node* node, WordMatrix::Term& term, std::u16string& description, const Styles& styles) {
  constexpr auto math = Ns::kMath;
  if (node->Is(math, "box")) {
    term.kind = WordMatrix::Term::kBox;
    auto* props = node->First(math, "boxPr");
    auto* no_break = First(props, math, "noBreak");
    auto* op = First(props, math, "opEmu");
    term.keep_box = (no_break && On(no_break->Attr("val", math))) || (op && On(op->Attr("val", math)));
    ReadMathBreak(props, term);
    return ReadMatrixCell(node->First(math, "e"), term.base, description, styles);
  }
  if (node->Is(math, "phant")) {
    term.kind = WordMatrix::Term::kPhantom;
    auto* props = node->First(math, "phantPr");
    auto flag = [&](const char* name, bool absent = false) {
      auto* child = First(props, math, name);
      return child ? On(child->Attr("val", math)) : absent;
    };
    term.phantom_visible = flag("show", true);
    term.zero_width = flag("zeroWid");
    term.zero_ascent = flag("zeroAsc");
    term.zero_descent = flag("zeroDesc");
    std::u16string hidden;
    return ReadMatrixCell(node->First(math, "e"), term.base, term.phantom_visible ? description : hidden, styles);
  }
  if (node->Is(math, "borderBox")) {
    term.kind = WordMatrix::Term::kBorderBox;
    auto* props = node->First(math, "borderBoxPr");
    constexpr std::array names{"hideLeft", "hideTop", "hideRight", "hideBot", "strikeH", "strikeV", "strikeBLTR", "strikeTLBR"};
    for (size_t i = 0; i < names.size(); ++i) {
      auto* option = First(props, math, names[i]);
      term.border_rules[i] = (i < 4) != (option && On(option->Attr("val", math)));
    }
    return ReadMatrixCell(node->First(math, "e"), term.base, description, styles);
  }
  if (node->Is(math, "bar")) {
    term.kind = WordMatrix::Term::kOverUnderBar;
    auto* position = First(node->First(math, "barPr"), math, "pos");
    // Word defaults to an underbar when the position is omitted (MS-OI29500).
    term.group_above = Attr(position, "val", math) == "top";
    if (!ReadMatrixCell(node->First(math, "e"), term.base, description, styles)) return false;
    description += term.group_above ? u'̅' : u'̲';
    return true;
  }
  if (node->Is(math, "groupChr")) {
    term.kind = WordMatrix::Term::kGroupChar;
    auto* props = node->First(math, "groupChrPr");
    auto* mark = First(props, math, "chr");
    term.text = mark ? base::UTF8ToUTF16(mark->Attr("val", math)) : u"⏟";
    term.group_above = Attr(First(props, math, "pos"), "val", math) == "top";
    auto* align = First(props, math, "vertJc");
    term.group_align_top = !align || align->Attr("val", math) == "top";
    if (!ReadMatrixCell(node->First(math, "e"), term.base, description, styles)) return false;
    description += term.text;
    return true;
  }
  if (node->Is(math, "acc")) {
    term.kind = WordMatrix::Term::kAccent;
    auto* mark = First(node->First(math, "accPr"), math, "chr");
    term.text = mark ? base::UTF8ToUTF16(mark->Attr("val", math)) : u"̂";
    if (!ReadMatrixCell(node->First(math, "e"), term.base, description, styles)) return false;
    description += term.text;
    return true;
  }
  if (node->Is(math, "limLow") || node->Is(math, "limUpp")) {
    term.kind = node->Is(math, "limLow") ? WordMatrix::Term::kLowerLimit : WordMatrix::Term::kUpperLimit;
    if (!ReadMatrixCell(node->First(math, "e"), term.base, description, styles)) return false;
    description += term.kind == WordMatrix::Term::kLowerLimit ? u"_(" : u"^(";
    if (!ReadMatrixCell(node->First(math, "lim"), term.sub, description, styles)) return false;
    description += u')';
    return true;
  }
  if (node->Is(math, "func")) {
    term.kind = WordMatrix::Term::kFunction;
    return ReadMatrixCell(node->First(math, "fName"), term.base, description, styles) &&
           ReadMatrixCell(node->First(math, "e"), term.sub, description, styles);
  }
  if (IsMathScript(node)) return ReadScript(node, term, description, styles);
  if (node->Is(math, "f")) return ReadFraction(node, term, description, styles);
  if (node->Is(math, "m") || node->Is(math, "d") || node->Is(math, "eqArr")) {
    const bool equations = node->Is(math, "eqArr");
    const bool delimiter = node->Is(math, "d");
    term.kind = delimiter ? WordMatrix::Term::kDelimiter :
                equations ? WordMatrix::Term::kEquationArray : WordMatrix::Term::kMatrix;
    auto* props = node->First(math, "dPr");
    auto glyph = [&](const char* key, const char16_t* fallback) {
      auto* child = First(props, math, key);
      return child ? base::UTF8ToUTF16(child->Attr("val", math)) : std::u16string(fallback);
    };
    if (delimiter) {
      term.match_delimiter = Attr(First(props, math, "shp"), "val", math) == "match";
      term.open = glyph("begChr", u"(");
      term.separator = glyph("sepChr", u"|");
      term.close = glyph("endChr", u")");
      if (auto* grow = First(props, math, "grow")) term.grow = On(grow->Attr("val", math));
      description += term.open;
    }
    auto* matrix_props = node->First(math, equations ? "eqArrPr" : "mPr");
    if (matrix_props) {
      auto number = [&](std::string_view name, int limit) {
        return Units(Attr(matrix_props->First(math, name), "val", math), 1, 0, 0, limit);
      };
      term.base_justification = Attr(matrix_props->First(math, "baseJc"), "val", math);
      if (auto* hide = matrix_props->First(math, "plcHide")) term.hide_placeholders = On(hide->Attr("val", math));
      term.row_rule = number("rSpRule", 4);
      if (equations) {
        if (auto* flag = matrix_props->First(math, "maxDist")) term.max_distribution = On(flag->Attr("val", math));
        if (auto* flag = matrix_props->First(math, "objDist")) term.object_distribution = On(flag->Attr("val", math));
      }
      term.column_rule = number("cGpRule", 4);
      term.row_spacing = number("rSp", 65535);
      term.column_gap = number("cGp", 65535);
      term.minimum_column_twips = number("cSp", 65535);
    }
    if (auto* columns = First(matrix_props, math, "mcs")) {
      size_t end = 0;
      for (auto* column : columns->All(math, "mc")) {
        auto* pr = First(column, math, "mcPr");
        const int count = Units(Attr(First(pr, math, "count"), "val", math), 1, 1, 1, INT_MAX);
        end += count;
        const auto align = Attr(First(pr, math, "mcJc"), "val", math);
        using J = WordMatrix::Term::Justification;
        term.column_ends.emplace(end, align == "left" ? J::kLeft : align == "right" ? J::kRight : J::kCenter);
      }
    }
    if (equations) {
      for (auto* entry : node->All(math, "e")) {
        if (!term.rows.empty()) description += u"\n";
        WordMatrix::Cell line;
        if (!ReadMatrixCell(entry, line, description, styles)) return false;
        auto& parts = term.rows.emplace_back();
        parts.emplace_back();
        for (auto& run : line) {
          if (run.alignment_point) parts.emplace_back();
          run.alignment_point = false;
          if (run.kind == WordMatrix::Term::kText && run.text.contains(u'&')) {
            std::u16string text = std::move(run.text);
            size_t start = 0;
            for (size_t marker; (marker = text.find(u'&', start)) != text.npos; start = marker + 1) {
              if (marker > start) {
                auto& prefix = parts.back().emplace_back();
                prefix.family = run.family;
                prefix.text = text.substr(start, marker - start);
              }
              parts.emplace_back();
            }
            run.text = text.substr(start);
          }
          parts.back().push_back(std::move(run));
        }
      }
      return !term.rows.empty();
    }
    const auto rows = delimiter ? std::vector<Node*>{node} : node->All(math, "mr");
    for (auto* row : rows) {
      if (!term.rows.empty()) description += u"; ";
      auto& cells = term.rows.emplace_back();
      for (auto* entry : row->All(math, "e")) {
        if (!cells.empty()) description += delimiter ? term.separator : u", ";
        if (!ReadMatrixCell(entry, cells.emplace_back(), description, styles)) return false;
      }
      if (cells.empty()) return false;
    }
    description += term.close;
    return !term.rows.empty();
  }
  if (node->Is(math, "nary")) {
    term.kind = WordMatrix::Term::kNary;
    auto* properties = node->First(math, "naryPr");
    auto* character = First(properties, math, "chr");
    term.text = character ? base::UTF8ToUTF16(character->Attr("val", math)) : u"∫";
    const auto* limits = First(properties, math, "limLoc");
    auto position = limits ? limits->Attr("val", math) :
        (term.text.size() == 1 && term.text[0] >= u'∫' && term.text[0] <= u'∳' ? styles.integral_limits : styles.nary_limits);
    bool display = false;
    for (auto* ancestor = node->parent.get(); ancestor; ancestor = ancestor->parent.get()) {
      if (ancestor->Is(math, "oMathPara")) { display = true; break; }
      if (ancestor->Is(W, "p")) break;
    }
    term.stacked_limits = position.empty() ? limits || display : position == "undOvr";
    if (auto* grow = First(properties, math, "grow")) term.grow = On(grow->Attr("val", math));
    description += term.text;
    for (bool upper : {false, true}) {
      auto* hide = First(properties, math, upper ? "supHide" : "subHide");
      auto* arg = node->First(math, upper ? "sup" : "sub");
      if (!arg || (hide && On(hide->Attr("val", math)))) continue;
      description += upper ? u"^(" : u"_(";
      if (!ReadMatrixCell(arg, upper ? term.sup : term.sub, description, styles)) return false;
      description += u')';
    }
    return ReadMatrixCell(node->First(math, "e"), term.base, description, styles);
  }
  if (!node->Is(math, "rad")) return false;
  term.kind = WordMatrix::Term::kRadical;
  auto* hide = First(First(node, math, "radPr"), math, "degHide");
  const auto val = Attr(hide, "val", math);
  auto* degree = node->First(math, "deg");
  if (degree && (!hide || val == "0" || val == "false" || val == "off") &&
      !ReadMatrixCell(degree, term.degree, description, styles)) return false;
  description += u"√(";
  if (!ReadMatrixCell(node->First(math, "e"), term.base, description, styles)) return false;
  description += u')';
  return true;
}

// Unicode mathematical alphanumerics distinguish styled variables from ordinary
// text while keeping operators and digits upright in the default italic style.
std::u16string MathAlphabet(std::u16string_view text, Node* properties) {
  auto* normal = First(properties, Ns::kMath, "nor");
  const auto style = Attr(First(properties, Ns::kMath, "sty"), "val", Ns::kMath);
  if (normal && On(normal->Attr("val", Ns::kMath))) return std::u16string(text);
  const auto script = Attr(First(properties, Ns::kMath, "scr"), "val", Ns::kMath);
  const bool bold = style == "b" || style == "bi";
  const bool italic = style != "b";
  uint32_t latin = bold ? (italic ? 0x1d468 : 0x1d400) : 0x1d434;
  uint32_t greek = bold ? (italic ? 0x1d71c : 0x1d6a8) : 0x1d6e2;
  uint32_t digits = bold ? 0x1d7ce : 0;
  if (script == "double-struck") { latin = 0x1d538; greek = 0; digits = 0x1d7d8; }
  else if (script == "fraktur") { latin = bold ? 0x1d56c : 0x1d504; greek = digits = 0; }
  else if (script == "script") { latin = bold ? 0x1d4d0 : 0x1d49c; greek = digits = 0; }
  else if (script == "monospace") { latin = 0x1d670; greek = 0; digits = 0x1d7f6; }
  else if (script == "sans-serif") {
    latin = bold ? (style == "bi" ? 0x1d63c : 0x1d5d4) : (style == "i" ? 0x1d608 : 0x1d5a0);
    greek = bold ? (style == "bi" ? 0x1d790 : 0x1d756) : 0;
    digits = bold ? 0x1d7ec : 0x1d7e2;
  } else if (style == "p") return std::u16string(text);
  std::u16string out;
  for (char16_t ch : text) {
    uint32_t mapped = ch;
    if (ch >= u'A' && ch <= u'Z') mapped = latin + ch - u'A';
    else if (ch >= u'a' && ch <= u'z') mapped = latin + 26 + ch - u'a';
    else if (greek && ch >= u'Α' && ch <= u'Ω' && ch != 0x3a2) mapped = greek + ch - u'Α';
    else if (greek && ch >= u'α' && ch <= u'ω') mapped = greek + 26 + ch - u'α';
    else if (digits && ch >= u'0' && ch <= u'9') mapped = digits + ch - u'0';
    else if (greek) {
      constexpr std::u16string_view variants = u"∂ϵϑϰϕϱϖ";
      auto index = variants.find(ch);
      if (index != variants.npos) mapped = greek + 51 + index;
      else if (ch == u'ϴ') mapped = greek + 17;
      else if (ch == u'∇') mapped = greek + 25;
    }
    // Unicode assigns the historical letterlike symbols outside the math blocks.
    static constexpr std::pair<uint32_t, char16_t> exceptions[] = {
        {0x1d455, u'ℎ'}, {0x1d49d, u'ℬ'}, {0x1d4a0, u'ℰ'}, {0x1d4a1, u'ℱ'},
        {0x1d4a3, u'ℋ'}, {0x1d4a4, u'ℐ'}, {0x1d4a7, u'ℒ'}, {0x1d4a8, u'ℳ'},
        {0x1d4ad, u'ℛ'}, {0x1d4ba, u'ℯ'}, {0x1d4bc, u'ℊ'}, {0x1d4c4, u'ℴ'},
        {0x1d506, u'ℭ'}, {0x1d50b, u'ℌ'}, {0x1d50c, u'ℑ'}, {0x1d515, u'ℜ'},
        {0x1d51d, u'ℨ'}, {0x1d53a, u'ℂ'}, {0x1d53f, u'ℍ'}, {0x1d545, u'ℕ'},
        {0x1d547, u'ℙ'}, {0x1d548, u'ℚ'}, {0x1d549, u'ℝ'}, {0x1d551, u'ℤ'}};
    if (auto it = std::ranges::lower_bound(exceptions, mapped, {}, &std::pair<uint32_t, char16_t>::first);
        it != std::end(exceptions) && it->first == mapped) mapped = it->second;
    if (latin == 0x1d434 && ch == u'ı') mapped = 0x1d6a4;
    if (latin == 0x1d434 && ch == u'ȷ') mapped = 0x1d6a5;
    if (mapped <= 0xffff) out.push_back(static_cast<char16_t>(mapped));
    else {
      out.push_back(0xd800 + ((mapped - 0x10000) >> 10));
      out.push_back(0xdc00 + ((mapped - 0x10000) & 0x3ff));
    }
  }
  return out;
}

bool ReadMathObject(Node* node, WordMatrix::Term& term, std::u16string& description, const Styles& styles) {
  const size_t start = description.size();
  if (TryReadMathObject(node, term, description, styles)) return true;
  description.resize(start);
  term = {};
  auto collect = [&](auto& self, Node* part) -> void {
    if (part->Is(Ns::kMath, "t")) term.text += base::UTF8ToUTF16(part->Value());
    else if (Namespace(part->uri) == Ns::kMath && !part->Local().ends_with("Pr"))
      for (const auto& child : part->children) self(self, child.get());
  };
  collect(collect, node);
  description += term.text;
  return !term.text.empty();
}

bool ReadMatrixCell(Node* entry, WordMatrix::Cell& output, std::u16string& description, const Styles& styles) {
  constexpr auto math = Ns::kMath;
  if (!entry) return false;
  auto* size = First(entry->First(math, "argPr"), math, "argSz");
  WordMatrix::Term sized;
  const bool adjusted = size && base::StringToInt(size->Attr("val", math), &sized.argument_size) &&
                  sized.argument_size >= -2 && sized.argument_size <= 2 && sized.argument_size != 0;
  auto& terms = adjusted ? sized.base : output;
  for (const auto& child : entry->children) {
    if (Namespace(child->uri) != math || child->Is(math, "argPr")) continue;
    auto& term = terms.emplace_back();
    if (child->Is(math, "r")) {
      auto* run_properties = child->First(W, "rPr");
      if (run_properties) {
        Run run;
        RunProps(run_properties, false, run, styles.theme);
        term.font_size = run.size;
        term.bold = run.bold;
        term.italic = run.italic;
        term.rgb = run.rgb;
      }
      term.family = MathRunFamily(run_properties);
      if (!term.family.empty()) term.family = styles.ResolveMathFont(term.family);
      auto* align = First(child->First(math, "rPr"), math, "aln");
      term.alignment_point = align && On(align->Attr("val", math));
      for (auto* leaf : child->All(math, "t")) term.text += base::UTF8ToUTF16(leaf->Value());
      description += term.text;
      auto* props = child->First(math, "rPr");
      if (!term.text.empty() && WordMatrix::kBreakOperators.contains(term.text.front())) ReadMathBreak(props, term);
      if (!entry->Is(math, "fName") || First(props, math, "sty") || First(props, math, "scr")) term.text = MathAlphabet(term.text, props);
      continue;
    }
    if (!ReadMathObject(child.get(), term, description, styles)) terms.pop_back();
    else if (term.kind == WordMatrix::Term::kBox && !term.keep_box) {
      // A breakable box contributes its individual terms to the parent line.
      auto body = std::move(term.base);
      if (term.manual_break && !body.empty()) {
        body.front().manual_break = true;
        body.front().break_alignment = term.break_alignment;
      }
      terms.pop_back();
      for (auto& part : body) terms.push_back(std::move(part));
    }
  }
  if (adjusted && !terms.empty()) {
    sized.kind = WordMatrix::Term::kSizedArgument;
    output.push_back(std::move(sized));
  }
  return true;
}

void ReadMath(Node* equation, const Run& inherited, const Styles& styles, Block& block, Binding& binding) {
  constexpr auto math = Ns::kMath;
  auto make_object = [&] {
    auto value = std::make_shared<WordMatrix>();
    value->family = styles.ResolveMathFont(styles.math_family);
    value->fonts = styles.embedded_fonts;
    value->font_size = inherited.size;
    value->rgb = inherited.rgb;
    return value;
  };
  auto add = [&](std::shared_ptr<WordMatrix> value, std::u16string description) {
    auto& object = block.pictures.emplace_back();
    object.before_run = block.runs.size();
    object.description = std::move(description);
    object.matrix = std::move(value);
  };
  auto add_run = [&](Node* node, bool represented) {
    for (auto* leaf : node->All(math, "t")) {
      auto run = inherited;
      run.family = run.high_ansi_family = run.east_asian_family = run.complex_family = styles.math_family;
      RunProps(node->First(W, "rPr"), false, run, styles.theme);
      for (auto* family : {&run.family, &run.high_ansi_family, &run.east_asian_family, &run.complex_family})
        *family = styles.ResolveMathFont(*family);
      run.text = MathAlphabet(base::UTF8ToUTF16(leaf->Value()), node->First(math, "rPr"));
      run.math_source = represented;
      run.rotated_text = false;
      block.runs.push_back(std::move(run));
      binding.leaves.push_back(leaf);
    }
  };
  if (equation->Is(math, "oMathPara")) {
    auto* local = First(equation->First(math, "oMathParaPr"), math, "jc");
    auto align = local ? local->Attr("val", math) : styles.math_alignment;
    if (local || styles.display_math_defaults)
      block.alignment = block.WordAlignment(align == "left" || align == "right" ? align : "center");
    else align = std::string(block.DisplayAlignment());
    auto lines = equation->All(math, "oMath");
    if (!lines.empty()) {
      auto value = make_object();
      value->justification = align;
      value->break_binary = styles.break_binary;
      value->break_subtraction = styles.break_subtraction;
      if (styles.display_math_defaults) {
        value->left_margin = styles.math_left_margin;
        value->right_margin = styles.math_right_margin;
        value->wrap_indent = styles.math_wrap_indent;
        value->wrap_right = styles.math_wrap_right;
      } else value->wrap_indent = 0;
      std::u16string description;
      bool valid = true;
      for (auto* line : lines) {
        if (!description.empty()) description += u'\n';
        if (!ReadMatrixCell(line, value->display_lines.emplace_back(), description, styles)) { valid = false; break; }
      }
      const bool needs_layout = value->left_margin || value->right_margin || lines.size() > 1 || std::ranges::any_of(value->display_lines.front(), [](const auto& term) {
        return term.kind == WordMatrix::Term::kBox || term.manual_break || term.text.find_first_of(WordMatrix::kBreakOperators) != term.text.npos;
      });
      if (valid && needs_layout) {
        add(std::move(value), std::move(description));
        // Preserve searchable runs and their original XML bindings. The math
        // object draws these runs together with its fractions and other terms.
        for (auto* line : lines)
          for (auto* run : line->All(math, "r")) add_run(run, true);
        return;
      }
    }
  }
  // Place zero-advance phantoms and their neighbours in a single math coordinate system.
  if (equation->Is(math, "oMath") && equation->First(math, "phant")) {
    auto value = make_object();
    std::u16string description;
    if (ReadMatrixCell(equation, value->expression, description, styles)) {
      add(std::move(value), std::move(description));
      for (auto* run : equation->All(math, "r")) add_run(run, true);
      return;
    }
  }
  for (const auto& child : equation->children) {
    if (child->Is(math, "oMath")) {
      ReadMath(child.get(), inherited, styles, block, binding);
      continue;
    }
    if (child->Is(math, "r")) {
      add_run(child.get(), false);
      continue;
    }
    auto value = make_object();
    for (const auto& pr : child->children) {
      if (auto face = MathRunFamily(First(First(pr.get(), math, "ctrlPr"), W, "rPr")); !face.empty())
        value->family = styles.ResolveMathFont(face);
    }
    std::u16string description;
    if (ReadMathObject(child.get(), value->expression.emplace_back(), description, styles))
      add(std::move(value), std::move(description));
  }
}

void LocateRevision(Model& model, Node* change, WordRevision::Kind kind, Bookmark start, size_t first, size_t end) {
  if (!change || model.page_story || model.review_index.empty()) return;
  auto found = model.review_index.find({kind, Val(change, "id")});
  if (found == model.review_index.end()) return;
  Node* body = change;
  while (body && !body->Is(W, "body")) body = body->parent;
  if (!body) return;
  auto& revision = model.doc->word_revisions[found->second];
  revision.block = start.block;
  revision.first_run = start.first_run + first;
  revision.end_run = start.first_run + end;
}

void ReadInline(Model& model, Node* node, const Styles& styles, const Run& inherited, Block& block,
                Binding& binding, std::vector<WordField>& fields, InlineObjects& objects) {
  std::shared_ptr<const Run> sibling_base;
  for (const auto& child : node->children) {
    if (child->name.empty() || child->name.starts_with('#') || child->name.starts_with('?')) continue;
    if (IsAlternate(*child) || child->process_content) {
      block.editable = false;
      if (auto* branch = child->process_content ? child.get() : SelectBranch(*child, &*model.package, &model.links))
        ReadInline(model, branch, styles, inherited, block, binding, fields, objects);
      continue;
    }
    if (!fields.empty() && fields.back().suppress_button) {
      if (child->Is(W, "fldChar")) {
        const auto type = Val(child.get(), "fldCharType");
        if (type == "begin") fields.emplace_back().suppress_button = true;
        else if (type == "end") fields.pop_back();
      } else if (Namespace(child->uri) == W && !child->Is(W, "fldSimple") && !child->children.empty()) {
        ReadInline(model, child.get(), styles, inherited, block, binding, fields, objects);
      }
      continue;
    }
    if (child->Is(Ns::kMath, "oMath") || child->Is(Ns::kMath, "oMathPara")) {
      block.editable = false;
      if (!inherited.hidden) ReadMath(child.get(), inherited, styles, block, binding);
      continue;
    }
    if (Namespace(child->uri) != W) { block.editable = false; continue; }
    auto tag = child->Local();
    if (tag == "moveFrom" || tag == "moveTo") model.doc->reliable_page_fields = false;
    if (MoveBoundary(model, child.get())) { block.editable = false; continue; }
    if (!fields.empty() && fields.back().checkbox_emitted && node->Is(W, "r") &&
        tag != "fldChar" && tag != "rPr") {
      auto& field = fields.back();
      if (tag == "t") {
        if (field.form_result_id != SIZE_MAX) model.form_bindings[field.form_result_id].text.push_back(child.get());
        if (field.text_input) {
          auto& text = field.text_input->labels.front();
          if (!field.has_cached_text) text.clear();
          field.has_cached_text = true;
          text += base::UTF8ToUTF16(child->Value());
        }
      }
      continue;
    }
    if (tag == "sdt" && fields.empty() && ReadContentControl(model, child.get(), block, inherited, styles)) {
      ReadControlEnd(child.get(), block, inherited, styles);
      continue;
    }
    if (tag == "del") LocateRevision(model, child.get(), WordRevision::kDelete, objects.start, block.runs.size(), block.runs.size());
    if (tag == "r") {
      const size_t first = block.runs.size();
      auto* props = child->First(W, "rPr");
      if (First(props, W, "rPrChange")) block.editable = false;
      auto character_style = Val(First(props, W, "rStyle"));
      if (!sibling_base || sibling_base->character_style != character_style)
        sibling_base = styles.CharacterBase(inherited, std::move(character_style));
      Run style = *sibling_base;
      RunProps(props, false, style, styles.theme);
      if (style.fit_text) {
        for (auto* parent = node; parent; parent = parent->parent.get())
          if (parent->Is(W, "sdt")) { style.fit_text.reset(); break; }
      }
      ReadInline(model, child.get(), styles, style, block, binding, fields, objects);
      const bool has_direct = props && std::ranges::any_of(props->children, [](const auto& entry) {
        return !entry->name.empty() && !entry->name.starts_with('#') && !entry->Is(W, "rStyle");
      });
      block.word_run_bases.resize(block.runs.size());
      for (size_t i = first; i < block.runs.size(); ++i)
        if (!block.word_run_bases[i].style) block.word_run_bases[i] = {sibling_base, has_direct};
      LocateRevision(model, First(props, W, "rPrChange"), WordRevision::kRunFormat, objects.start, first, block.runs.size());
      continue;
    }
    // Leave hidden leaves in the package. Visible offsets and save bindings then
    // use the same sequence, even when a selection crosses hidden text.
    if (node->Is(W, "r") && inherited.hidden && tag != "fldChar" && tag != "instrText") continue;
    if (node->Is(W, "r") && tag == "ruby") {
      auto* base = child->First(W, "rubyBase");
      if (!base) continue;
      const size_t first = block.runs.size();
      ReadInline(model, base, styles, inherited, block, binding, fields, objects);
      auto* rt = child->First(W, "rt");
      if (!rt || first == block.runs.size()) continue;
      auto ruby = std::make_shared<WordRuby>();
      auto* props = child->First(W, "rubyPr");
      ruby->alignment = Val(First(props, W, "rubyAlign"));
      ruby->raise = Units(Val(First(props, W, "hpsRaise")), 1.5, -1, 0, 2048);
      const int base_size = Units(Val(First(props, W, "hpsBaseText")), 1.5,
          block.runs[first].size ? block.runs[first].size : 16, 1, 512);
      const int guide_size = Units(Val(First(props, W, "hps")), 1.5, std::max(1, base_size / 2), 1, 512);
      auto read_guide = [&](auto&& self, Node* parent) -> void {
        for (const auto& element : parent->children) {
          if (element->Is(W, "hyperlink")) { self(self, element.get()); continue; }
          if (!element->Is(W, "r")) continue;
          Run guide = inherited;
          guide.text.clear();
          guide.size = guide_size;
          guide.half_points = guide.complex_half_points = 0;
          auto* rp = element->First(W, "rPr");
          styles.Apply(Val(First(rp, W, "rStyle")), guide, nullptr);
          RunProps(rp, false, guide, styles.theme);
          if (guide.hidden) continue;
          for (auto* text : element->All(W, "t")) guide.text += base::UTF8ToUTF16(text->Value());
          if (!guide.text.empty()) ruby->guides.push_back(std::move(guide));
        }
      };
      read_guide(read_guide, rt);
      if (!ruby->guides.empty()) {
        for (size_t i = first; i < block.runs.size(); ++i) block.runs[i].ruby = ruby;
        block.has_inline_text = true;
        block.editable = false;
      }
      continue;
    }
    if (node->Is(W, "r") && (tag == "separator" || tag == "continuationSeparator")) {
      block.editable = false;
      auto& rule = block.pictures.emplace_back();
      rule.before_run = block.runs.size();
      rule.note_rule = tag == "separator" ? InlinePicture::NoteRule::kSeparator : InlinePicture::NoteRule::kContinuation;
      rule.rule_rgb = inherited.rgb.value_or(0);
      rule.size.set_height(inherited.size);
      continue;
    }
    if (node->Is(W, "r") && tag == "commentReference") {
      block.editable = false;
      const auto id = Val(child.get(), "id");
      if (!model.page_story && model.doc->word_comments.contains(id))
        model.comment_references.try_emplace(id, Bookmark{objects.start.block, objects.start.first_run + block.runs.size()});
      continue;
    }
    // A field inside the macro's display text can supply a cached argument
    // in either t or instrText. Keep it in order with the surrounding literals.
    if ((tag == "t" || tag == "instrText") && fields.size() > 1 && fields.back().result) {
      auto& parent = fields[fields.size() - 2];
      if (ReadingCondition(parent)) continue;
      if (parent.macro_button && !parent.result) {
        AppendFieldInstruction(parent, child->Value(), inherited.hidden);
        fields.back().emitted = true;
        continue;
      }
    }
    const bool endnote = tag == "endnoteReference" || tag == "endnoteRef";
    const bool note = endnote || tag == "footnoteReference" || tag == "footnoteRef";
    const bool hyphen = tag == "noBreakHyphen" || tag == "softHyphen";
    auto button = std::ranges::find_if(fields.rbegin(), fields.rend(), [](const auto& f) { return !f.button_target.empty(); });
    const bool nested_label = tag == "instrText" && button != fields.rend() && fields.back().result && &*button != &fields.back();
    if (node->Is(W, "r") && (nested_label || hyphen || tag == "sym" || tag == "t" || tag == "br" || tag == "cr" || tag == "tab" || note)) {
      Run run = inherited;
      run.chinese_charset = styles.chinese_fonts.contains(run.east_asian_family);
      run.source_break = tag == "br" || tag == "cr";
      run.text = tag == "t" || nested_label ? base::UTF8ToUTF16(child->Value()) : tag == "tab" ? u"\t" : u"\n";
      if (tag == "sym") {
        unsigned code = 0;
        const auto hex = Val(child.get(), "char");
        run.symbol_font = Val(child.get(), "font");
        if (hex.empty() || hex.size() > 4 || !base::HexStringToUInt(hex, &code) ||
            (code >= 0xd800 && code <= 0xdfff) || run.symbol_font.empty()) {
          block.editable = false;
          continue;
        }
        run.text.assign(1, static_cast<char16_t>(code));
      }
      if (hyphen) run.text = tag == "softHyphen" ? u"\u00ad" : u"\u2011";
      if (note) {
        block.editable = false;
        run.endnote_mark = endnote;
        run.footnote_mark = !endnote;
        run.text = u"#";
        if (tag == "footnoteReference" || tag == "endnoteReference") {
          if (!endnote) model.has_footnotes = true;
          model.doc->reliable_page_fields = false;
          int& id = endnote ? run.endnote_id : run.footnote_id;
          if (!base::StringToInt(Val(child.get(), "id"), &id)) id = -1;
          if (auto custom = Val(child.get(), "customMarkFollows"); !custom.empty() && On(custom)) run.text.clear();
        }
      }
      if (tag == "br" && (Val(child.get(), "type").empty() || Val(child.get(), "type") == "textWrapping")) {
        const auto clear = Val(child.get(), "clear");
        if (clear == "all") run.break_clear = Run::Clear::kAll;
        else if (clear == "left") run.break_clear = Run::Clear::kLeft;
        else if (clear == "right") run.break_clear = Run::Clear::kRight;
      }
      run.hard_page_break = tag == "br" && Val(child.get(), "type") == "page";
      run.column_break = tag == "br" && Val(child.get(), "type") == "column";
      run.field_content = !fields.empty();
      if ((tag == "t" || nested_label) && !fields.empty()) {
        if (!run.text.empty()) {
          for (auto& field : fields)
            if (field.result && field.macro_button) field.button_displayed = true;
        }
        const auto& field = fields.back();
        if (model.doc->shade_word_forms && field.result && First(First(field.start, W, "ffData"), W, "textInput")) {
          const auto words = FieldTokens(field.instruction);
          run.form_shading = !words.empty() && base::EqualsCaseInsensitiveASCII(words.front(), "FORMTEXT");
        }
        ApplyField(fields.back(), run, block, styles, model);
        if (run.ref_char_format) model.ref_format_sources.emplace(child.get(), field.instruction_run.get());
        run.toc_page = !run.field_target.empty() && !run.text_reference &&
            std::ranges::any_of(fields, [](const WordField& f) { return f.toc_separator != nullptr; });
        if (model.page_story && !run.field_code.empty())
          model.story_section_fields.emplace(child.get(), fields.back().start.get());
      }
      if (button != fields.rend() && (button->result || nested_label || (&*button != &fields.back() && fields.back().result))) {
        SetWordLink(block, run, button->button_target);
        button->button_displayed = true;
      }
      if (tag != "t" || run.text.empty() || run.math_source) run.combined.reset();
      if (tag != "t" || run.text.empty() || run.math_source || run.fit_text || run.rtl != block.bidi)
        run.rotated_text = false;
      if (run.combined || run.rotated_text) block.has_inline_text = true;
      binding.leaves.push_back(child.get());
      block.runs.push_back(std::move(run));
    } else if (node->Is(W, "r") && tag == "ptab") {
      if (!model.page_story) block.editable = false;
      const auto align = Val(child.get(), "alignment");
      const auto relative = Val(child.get(), "relativeTo");
      using Alignment = WordPositionTab::Alignment;
      if ((align == "left" || align == "center" || align == "right") &&
          (relative == "margin" || relative == "indent")) {
        block.position_tabs.push_back({block.runs.size(),
            align == "center" ? Alignment::kCenter : align == "right" ? Alignment::kRight : Alignment::kLeft,
            relative == "indent", block.pictures.size(), ReadTabLeader(child.get())});
      }
    } else if (tag == "bookmarkStart" || tag == "bookmarkEnd" || tag == "commentRangeStart" || tag == "commentRangeEnd") {
      if (!fields.empty() && !fields.back().result && (tag == "bookmarkStart" || tag == "bookmarkEnd")) {
        auto& field = fields.back();
        ReadFieldButton(field, fields.size() > 1);
        if (field.macro_button || !field.button_target.empty()) {
          std::string name = Val(child.get(), "name");
          if (tag == "bookmarkEnd") {
            auto it = model.open_bookmarks.find(Val(child.get(), "id"));
            if (it != model.open_bookmarks.end()) name = it->second;
          }
          if (!name.empty()) field.instruction_bookmarks.push_back({field.instruction.size(), std::move(name), tag == "bookmarkStart"});
        }
      }
      ReadRangeBoundary(model, child.get(), {objects.start.block, objects.start.first_run + block.runs.size()});
    } else if (tag == "hyperlink") {
      Run linked = inherited;
      linked.bookmark_link = -1;
      const auto id = Attr(child.get(), "id", Ns::kOfficeRel);
      const auto anchor = Val(child.get(), "anchor");
      const auto tip = Val(child.get(), "tooltip");
      if (auto imported = model.imported_hyperlinks.find(child.get()); imported != model.imported_hyperlinks.end())
        SetExternalLink(block, linked, imported->second, anchor, tip);
      else if (id.empty()) SetWordLink(block, linked, anchor, tip);
      else if (const auto* target = ExternalHyperlinkTarget(model.links, id))
        SetExternalLink(block, linked, *target, anchor, tip);
      ReadInline(model, child.get(), styles, linked, block, binding, fields, objects);
    } else if (tag == "smartTag" || tag == "customXml" ||
               tag == "ins" || tag == "moveTo" || tag == "sdt" || tag == "sdtContent" || tag == "fldSimple") {
      if (tag == "sdt" || tag == "ins" || tag == "moveTo") block.editable = false;
      if (tag == "fldSimple") {
        if (!model.page_story) {
          objects.has_body_field = true;
          if (!fields.empty()) block.editable = false;
        }
        if (!fields.empty()) ReadFieldButton(fields.back(), fields.size() > 1);
        auto lock = Val(child.get(), "fldLock");
        auto dirty = Val(child.get(), "dirty");
        fields.push_back({Val(child.get(), "instr"), true, false, !lock.empty() && On(lock), !dirty.empty() && On(dirty), child.get()});
        fields.back().nested = fields.size() > 1;
        fields.back().position = {objects.start.block, objects.start.first_run + block.runs.size()};
        ReadFieldButton(fields.back(), fields.size() > 1);
        if (fields.back().suppress_button) {
          if (!model.page_story) block.editable = false;
          fields.pop_back();
          continue;
        }
        const auto words = FieldTokens(fields.back().instruction);
        if (!model.page_story && !fields.back().locked && !words.empty() && child->parent && child->parent->Is(W, "p") &&
            base::EqualsCaseInsensitiveASCII(words[0], "TOC"))
          fields.back().toc_separator = child.get();
        ReadCaptionField(styles, fields.back(), fields.size() > 1);
        EmitCheckbox(model, fields.back(), block, inherited);
        if (fields.back().form_result_id != SIZE_MAX) model.form_bindings[fields.back().form_result_id].end = child.get();
      }
      const size_t first = block.runs.size();
      ReadInline(model, child.get(), styles, inherited, block, binding, fields, objects);
      if (tag == "sdt") ReadControlEnd(child.get(), block, inherited, styles);
      if (tag == "ins") LocateRevision(model, child.get(), WordRevision::kInsert, objects.start, first, block.runs.size());
      if (tag == "fldSimple" && !fields.empty()) {
        CollectEntryField(model, fields.back(), child.get());
        if (fields.back().toc_separator)
          model.contents.push_back({child.get(), child.get(), fields.back().instruction});
        FinishFieldButton(model, fields.back(), block, binding, inherited, objects.start.first_run);
        if (fields.size() > 1 && ReadingCondition(fields[fields.size()-2]))
          FinishConditionOperand(fields[fields.size()-2], fields.back(), styles, *model.package);
        AddMissingFieldResult(model, fields.back(), child.get(), block, binding, inherited, styles);
        if (!model.page_story && !HasInlineFieldResult(fields.back(), objects, block)) block.editable = false;
        FinishFormText(model, fields.back());
        fields.pop_back();
      }
    } else if (tag == "object") {
      block.editable = false;
      ReadObjectPreview(model, child.get(), inherited, block);
    } else if (tag == "pict" || tag == "drawing") {
      if (model.page_story) objects.story_drawing = true;
      else block.editable = false;
      if (tag == "drawing") {
        objects.has_drawing = true;
        ReadPicture(model, child.get(), block.runs.size(), block, inherited.word_position, styles.theme);
      }
      if (!model.imported_drawing_parts.contains(child.get())) CollectWordObjects(child.get(), objects);
    } else if (tag == "fldChar") {
      const auto type = Val(child.get(), "fldCharType");
      if (!model.page_story) {
        objects.has_body_field = true;
        if ((type == "begin") != fields.empty() || (type != "begin" && type != "separate" && type != "end"))
          block.editable = false;
      }
      if (!fields.empty()) ReadFieldButton(fields.back(), fields.size() > 1);
      if (type == "begin") {
        auto lock = Val(child.get(), "fldLock");
        auto dirty = Val(child.get(), "dirty");
        auto& field = fields.emplace_back();
        field.start = child.get();
        field.nested = fields.size() > 1;
        field.field_character_size = inherited.size;
        field.position = {objects.start.block, objects.start.first_run + block.runs.size()};
        field.locked = !lock.empty() && On(lock);
        field.dirty = !dirty.empty() && On(dirty);
      }
      else if (type == "separate" && !fields.empty()) {
        auto& field = fields.back();
        field.separator = child.get();
        const auto words = FieldTokens(field.instruction);
        if (!field.locked && !words.empty() && base::EqualsCaseInsensitiveASCII(words[0], "TOC"))
          field.toc_separator = child.get();
        fields.back().result = true;
        ReadCaptionField(styles, fields.back(), fields.size() > 1);
        EmitCheckbox(model, fields.back(), block, inherited);
      } else if (type == "end" && !fields.empty()) {
        CollectEntryField(model, fields.back(), child.get());
        FinishFieldButton(model, fields.back(), block, binding, inherited, objects.start.first_run);
        if (fields.back().toc_separator)
          model.contents.push_back({fields.back().toc_separator, child.get(), fields.back().instruction});
        if (!fields.back().result) ReadCaptionField(styles, fields.back(), fields.size() > 1);
        if (fields.size() > 1 && ReadingCondition(fields[fields.size()-2]))
          FinishConditionOperand(fields[fields.size()-2], fields.back(), styles, *model.package);
        AddMissingFieldResult(model, fields.back(), child.get(), block, binding, inherited, styles);
        EmitCheckbox(model, fields.back(), block, inherited);
        if (fields.back().form_result_id != SIZE_MAX) {
          auto& form = model.form_bindings[fields.back().form_result_id];
          form.end = child.get();
          form.missing_separator = !fields.back().result;
        }
        if (!model.page_story && !HasInlineFieldResult(fields.back(), objects, block)) block.editable = false;
        FinishFormText(model, fields.back());
        fields.pop_back();
      }
    } else if (tag == "instrText" && !fields.empty()) {
      auto& field = fields.back();
      const auto fragment = child->Value();
      if (!field.result && !field.instruction_run && field.instruction.find_first_not_of(base::kWhitespaceASCII) == std::string::npos) {
        auto first = fragment.find_first_not_of(base::kWhitespaceASCII);
        if (first != fragment.npos && std::string_view("RrDdTt").contains(fragment[first])) {
          field.instruction_style = std::make_shared<Run>(inherited);
          field.instruction_run = node;
        }
      }
      AppendFieldInstruction(field, fragment, inherited.hidden);
      if (fields.size() > 1 && !fields.back().result) ReadFieldButton(fields.back(), true);
    } else if (tag != "rPr" && tag != "pPr" && tag != "bookmarkEnd" &&
               tag != "commentRangeStart" && tag != "commentRangeEnd" && tag != "proofErr" &&
               tag != "permStart" && tag != "permEnd" && tag != "lastRenderedPageBreak") {
      block.editable = false;
    }
  }
}

std::pair<double, double> VmlPair(std::string_view value, double fallback) {
  size_t sep = value.find(',');
  if (sep == value.npos) return {fallback, fallback};
  return {ShapeUnit(value.substr(0, sep), fallback), ShapeUnit(value.substr(sep + 1), fallback)};
}

bool ShapeElement(const Node& node) {
  return !node.name.empty() && node.name.front() != '#' && node.name.front() != '?';
}

Node* OnlyShapeElement(Node* parent) {
  Node* element = nullptr;
  if (parent) for (const auto& child : parent->children) {
    if (!ShapeElement(*child)) continue;
    if (element) return nullptr;
    element = child.get();
  }
  return element;
}

Node* ShapeProperties(Node* shape) {
  return DrawingChild(shape, shape->uri == kWpg ? "grpSpPr" : "spPr", shape->uri);
}

bool SupportedShape(Node* shape) {
  const bool group = shape->uri == kWpg && (shape->Local() == "wgp" || shape->Local() == "grpSp");
  if (!group && (shape->uri != kWps || shape->Local() != "wsp")) return false;
  auto* props = ShapeProperties(shape);
  auto* transform = First(props, A, "xfrm");
  if (!transform) return false;
  if (group) {
    if (!First(transform, A, "chExt")) return false;
    for (const auto& child : shape->children) {
      if (!ShapeElement(*child)) continue;
      if (child->uri == kWpg && (child->Local() == "grpSpPr" || child->Local() == "cNvGrpSpPr")) continue;
      if (!SupportedShape(child.get())) return false;
    }
    return true;
  }
  auto* geom = First(props, A, "prstGeom");
  const auto name = Attr(geom, "prst");
  auto* adj = First(geom, A, "avLst");
  if ((name != "star5" && First(adj, A, "gd")) || First(props, A, "gradFill") || First(props, A, "blipFill") ||
      First(props, A, "pattFill") || First(props, A, "custGeom")) return false;
  return name == "rect" || name == "ellipse" || name == "triangle" || name == "rightArrow" ||
         name == "star5" || name == "line" || name == "straightConnector1";
}

gfx::Rect NativeShapeBounds(Node* shape, bool& bottom, WordShapeAnchor& placement) {
  std::vector<Node*> chain{shape};
  auto* root = shape;
  while (root->parent && root->parent->uri == kWpg) {
    root = root->parent;
    chain.push_back(root);
  }
  auto* data = root->parent.get();
  auto* graphic = data ? data->parent.get() : nullptr;
  auto* anchor = graphic ? graphic->parent.get() : nullptr;
  if (!anchor || anchor->Local() != "anchor" || (anchor->uri != kWp && anchor->uri != kStrictWp)) return {};
  auto* hor = DrawingChild(anchor, "positionH", anchor->uri);
  auto* ver = DrawingChild(anchor, "positionV", anchor->uri);
  placement.layout_in_cell = !anchor->Attr("layoutInCell").empty() && On(anchor->Attr("layoutInCell"));
  using Origin = WordShapeAnchor::Origin;
  placement.horizontal = Attr(hor, "relativeFrom") == "column" ? Origin::kColumn :
                         Attr(hor, "relativeFrom") == "margin" ? Origin::kMargin : Origin::kPage;
  placement.vertical = Attr(ver, "relativeFrom") == "paragraph" ? Origin::kParagraph :
                       Attr(ver, "relativeFrom") == "margin" ? Origin::kMargin : Origin::kPage;
  auto number = [](Node* node, const char* key) {
    int64_t value = 0;
    return base::StringToInt64(Attr(node, key), &value) ? double(value) : 0.;
  };
  auto offset = [&](Node* axis) {
    return Units(Value(DrawingChild(axis, "posOffset", anchor->uri)), 9525, 0, -32768, 32768);
  };
  double x = offset(hor), y = offset(ver);
  auto* extent = DrawingChild(anchor, "extent", anchor->uri);
  double w = number(extent, "cx") / 9525., h = number(extent, "cy") / 9525.;
  placement.relative_size = ReadRelativeSize(anchor);
  if ((!w && placement.relative_size.width.fraction > 0) || (!h && placement.relative_size.height.fraction > 0)) {
    // Supply a coordinate space for group members until the anchor's section is laid out.
    const auto fallback = placement.relative_size.Resolve(WordSection{}, 1, {});
    if (!w) w = fallback.width();
    if (!h) h = fallback.height();
  }
  placement.cell_drawing = gfx::Rect(base::ClampRound(x), base::ClampRound(y),
      base::ClampRound(std::clamp(w, 0., 32768.)), base::ClampRound(std::clamp(h, 0., 32768.)));
  if (placement.layout_in_cell) {
    placement.cell_x_align = Value(DrawingChild(hor, "align", anchor->uri));
    placement.cell_y_align = Value(DrawingChild(ver, "align", anchor->uri));
  }
  gfx::Transform orientation;
  auto orient = [&](Node* transform) {
    gfx::Transform local;
    Orient(local, transform);
    if (local.IsIdentity()) return;
    auto* native = First(transform, A, "ext");
    double cx = number(native, "cx") / 9525., cy = number(native, "cy") / 9525.;
    const double sx = cx > 0 && w > 0 ? w / cx : 1., sy = cy > 0 && h > 0 ? h / cy : 1.;
    orientation.Translate(x + w / 2, y + h / 2);
    orientation.Scale(sx, sy);
    orientation.PreConcat(local);
    orientation.Scale(1 / sx, 1 / sy);
    orientation.Translate(-x - w / 2, -y - h / 2);
  };
  for (size_t i = chain.size() - 1; i > 0; --i) {
    auto* group = First(ShapeProperties(chain[i]), A, "xfrm");
    orient(group);
    auto* coords = First(group, A, "chExt");
    auto* origin = First(group, A, "chOff");
    auto* member = First(ShapeProperties(chain[i - 1]), A, "xfrm");
    auto* off = First(member, A, "off");
    auto* ext = First(member, A, "ext");
    if (number(coords, "cx") <= 0 || number(coords, "cy") <= 0) return {};
    double sx = w / number(coords, "cx"), sy = h / number(coords, "cy");
    x += sx * (number(off, "x") - number(origin, "x"));
    y += sy * (number(off, "y") - number(origin, "y"));
    w = sx * number(ext, "cx");
    h = sy * number(ext, "cy");
  }
  orient(First(ShapeProperties(shape), A, "xfrm"));
  if (!orientation.IsIdentity()) placement.orientation = std::make_shared<gfx::Transform>(orientation);
  if (!std::isfinite(x + y + w + h) || w < 0 || h < 0) return {};
  bottom = Attr(DrawingChild(shape, "bodyPr", kWps), "anchor") == "b";
  return {base::ClampRound(std::clamp(x, -32768., 32768.)), base::ClampRound(std::clamp(y, -32768., 32768.)),
          base::ClampRound(std::clamp(w, 0., 32768.)), base::ClampRound(std::clamp(h, 0., 32768.))};
}

std::optional<uint32_t> ShapePaint(Node* props, Node* ref, const WordTheme& theme) {
  if (First(props, A, "noFill")) return {};
  auto* source = First(props, A, "solidFill");
  if (!source && Attr(ref, "idx") != "0") source = ref;
  if (source) for (const auto& node : source->children)
    if (auto color = WordDrawingColor(node.get(), theme)) return color;
  return {};
}

std::optional<WordPolygon> NativeShape(Node* shape, const WordTheme& theme) {
  if (!SupportedShape(shape)) return {};
  WordPolygon polygon{};
  bool bottom = false;
  auto bounds = NativeShapeBounds(shape, bottom, polygon.anchor);
  if (!bounds.width() && !bounds.height()) return {};
  auto* props = ShapeProperties(shape);
  const auto preset = Attr(First(props, A, "prstGeom"), "prst");
  auto* style = DrawingChild(shape, "style", kWps);
  polygon.color = ShapePaint(props, First(style, A, "fillRef"), theme).value_or(0);
  auto* line = First(props, A, "ln");
  auto* ref = First(style, A, "lnRef");
  polygon.stroke = ShapePaint(line, ref, theme);
  size_t index = 0;
  double width_emu = base::StringToSizeT(Attr(ref, "idx"), &index) && index && index <= theme.line_widths.size() ?
                     theme.line_widths[index - 1] : 9525.;
  polygon.stroke_width = std::clamp(ShapeUnit(Attr(line, "w"), width_emu) / 9525., .1, 512.);
  SkPathBuilder path;
  auto vertex = [&](double x, double y) {
    SkPoint point{float(bounds.x() + x * bounds.width()), float(bounds.y() + y * bounds.height())};
    if (path.isEmpty()) path.moveTo(point);
    else path.lineTo(point);
  };
  if (preset == "ellipse") path.addOval(SkRect::MakeXYWH(bounds.x(), bounds.y(), bounds.width(), bounds.height()));
  else if (preset == "rect") path.addRect(SkRect::MakeXYWH(bounds.x(), bounds.y(), bounds.width(), bounds.height()));
  else if (preset == "line" || preset == "straightConnector1") {
    vertex(0, 0); vertex(1, 1); polygon.color = 0;
    SkPathBuilder ends;
    auto triangle = [&](Node* end, bool tail) {
      if (Attr(end, "type") != "triangle") return;
      double vx = bounds.width(), vy = bounds.height();
      double norm = std::hypot(vx, vy);
      if (!norm) return;
      double x = tail ? bounds.right() : bounds.x(), y = tail ? bounds.bottom() : bounds.y();
      vx *= (tail ? 1. : -1.) / norm;
      vy *= (tail ? 1. : -1.) / norm;
      auto dimension = [&](const char* name) {
        auto dim = Attr(end, name);
        return polygon.stroke_width * (dim == "sm" ? 2 : dim == "lg" ? 5 : 3);
      };
      const double length = dimension("len"), half = dimension("w") / 2;
      ends.moveTo(x, y);
      ends.lineTo(x - length * vx + half * vy, y - length * vy - half * vx);
      ends.lineTo(x - length * vx - half * vy, y - length * vy + half * vx);
      ends.close();
    };
    triangle(First(line, A, "headEnd"), false);
    triangle(First(line, A, "tailEnd"), true);
    polygon.line_ends = ends.detach();
  } else {
    if (preset == "triangle") { vertex(.5, 0); vertex(1, 1); vertex(0, 1); }
    else if (preset == "rightArrow") {
      double head = 1 - .5 * std::min(bounds.width(), bounds.height()) / std::max(1, bounds.width());
      vertex(0, .25); vertex(head, .25); vertex(head, 0); vertex(1, .5); vertex(head, 1); vertex(head, .75); vertex(0, .75);
    } else {
      SlideGeometry star{};
      star.kind = SlideGeometry::Kind::kStar5;
      ApplyPresetAdjustments(First(props, A, "prstGeom"), star);
      for (const auto point : SlideGeometry::StarPoints(1, 1, star.adjustment)) vertex(point.x(), point.y());
    }
    path.close();
  }
  polygon.path = path.detach();
  if (polygon.path.isEmpty()) return {};
  return polygon;
}

gfx::Rect ShapeBounds(Node* shape, const WordSection& doc, bool& bottom, WordShapeAnchor& anchor) {
  if (shape && shape->uri == kWps) return NativeShapeBounds(shape, bottom, anchor);
  if (!shape || shape->uri != "urn:schemas-microsoft-com:vml") return {};
  std::vector<Node*> chain{shape};
  for (Node* group = shape->parent; group && group->Local() == "group" && group->uri == shape->uri;
       group = group->parent) chain.push_back(group);
  double x = 0, y = 0, sx = 1, sy = 1, width = 0, height = 0;
  for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
    auto props = ShapeStyle(*it);
    if (it == chain.rbegin() && props["position"] != "absolute") return {};
    width = ShapeUnit(props["width"]) * sx;
    height = ShapeUnit(props["height"]) * sy;
    x += (ShapeUnit(props["left"]) + ShapeUnit(props["margin-left"])) * sx;
    y += (ShapeUnit(props["top"]) + ShapeUnit(props["margin-top"])) * sy;
    if (it == chain.rbegin()) {
      anchor.center_x = props["mso-position-horizontal"] == "center";
      anchor.center_y = props["mso-position-vertical"] == "center";
      anchor.relative_to_margin = props["mso-position-vertical-relative"] == "margin";
      if (anchor.center_x) x = (doc.paper_width - width) / 2;
      if (anchor.center_y) {
        const int top = anchor.relative_to_margin ? doc.margin_top : 0;
        const int bottom_margin = anchor.relative_to_margin ? doc.margin_bottom : 0;
        y = (doc.paper_height + top - bottom_margin - height) / 2;
      }
    }
    if (*it == shape) { bottom = props["v-text-anchor"] == "bottom"; break; }
    auto [cw, ch] = VmlPair(Attr(*it, "coordsize"), 1000);
    if (cw <= 0 || ch <= 0) return {};
    auto [ox, oy] = VmlPair(Attr(*it, "coordorigin"), 0);
    sx = width / cw;
    sy = height / ch;
    x -= ox * sx;
    y -= oy * sy;
  }
  if (!std::isfinite(x + y + width + height) || width <= 0 || height <= 0) return {};
  // Keep the shape relative to its anchor so page setup and undo can reflow it.
  const auto offset = anchor.Offset(doc);
  x -= offset.x();
  y -= offset.y();
  return gfx::Rect(base::ClampRound(std::clamp(x, -32768.0, 32768.0)),
                   base::ClampRound(std::clamp(y, -32768.0, 32768.0)),
                   base::ClampRound(std::min(width, 32768.0)), base::ClampRound(std::min(height, 32768.0)));
}

Node* VmlTemplate(Model& model, Node* shape) {
  auto type = shape->Attr("type");
  if (!type.starts_with('#')) return nullptr;
  Node* root = shape;
  while (root->parent) root = root->parent;
  auto [entry, fresh] = model.vml_templates.try_emplace(root);
  if (fresh) {
    auto index = [&](auto&& self, Node* node) -> void {
      if (node->uri == shape->uri && node->Local() == "shapetype")
        entry->second.try_emplace(node->Attr("id"), node);
      for (const auto& child : node->children) self(self, child.get());
    };
    index(index, root);
  }
  auto found = entry->second.find(type.substr(1));
  return found == entry->second.end() ? nullptr : found->second;
}

std::optional<WordPolygon> ReadPolygon(Model& model, Node* shape, const WordSection& doc) {
  Node* preset = VmlTemplate(model, shape);
  auto property = [&](const char* name) {
    auto value = shape->Attr(name);
    return value.empty() ? Attr(preset, name) : value;
  };
  auto child = [&](const char* name) {
    auto* item = DrawingChild(shape, name, shape->uri);
    return item ? item : DrawingChild(preset, name, shape->uri);
  };
  auto color = [&](const char* key, uint32_t fallback) {
    auto text = property(key);
    if (text.starts_with('#')) return ReadRgb(text.substr(1, 6)).value_or(fallback);
    if (text.starts_with("white")) return uint32_t{0xffffff};
    if (text.starts_with("black")) return uint32_t{0};
    return fallback;
  };
  WordPolygon polygon{};
  bool bottom = false;
  auto rect = ShapeBounds(shape, doc, bottom, polygon.anchor);
  auto [width, height] = VmlPair(property("coordsize"), 21600);
  auto [ox, oy] = VmlPair(property("coordorigin"), 0);
  if (rect.IsEmpty() || width <= 0 || height <= 0) return {};
  if (DrawingChild(shape, "imagedata", shape->uri)) return {};
  auto path = shape->Attr("path");
  if (path.empty()) path = Attr(DrawingChild(shape, "path", shape->uri), "v");
  if (path.empty()) path = Attr(preset, "path");
  if (path.empty()) path = Attr(DrawingChild(preset, "path", shape->uri), "v");
  if (path.empty() || path.size() > 65536) return {};
  auto opacity = Attr(child("fill"), "opacity");
  const bool fixed = opacity.ends_with('f');
  if (fixed) opacity.pop_back();
  const double alpha = ShapeUnit(opacity, fixed ? 65536 : 1) / (fixed ? 65536 : 1);
  if (property("filled") != "f" && property("filled") != "false")
    polygon.color = (uint32_t(std::lround(std::clamp(alpha, 0., 1.) * 255)) << 24) | color("fillcolor", 0xffffff);
  if (property("stroked") != "f" && property("stroked") != "false") {
    polygon.stroke = 0xff000000 | color("strokecolor", 0);
    polygon.stroke_width = std::clamp(ShapeUnit(property("strokeweight"), 1.), .1, 512.);
  }

  std::vector<double> adjustments, guides;
  auto adjustments_for = [&](Node* node) {
    auto list = Attr(node, "adj");
    size_t i = 0;
    for (auto token : base::SplitStringPiece(list, ",", base::TRIM_WHITESPACE, base::SPLIT_WANT_ALL)) {
      if (i == adjustments.size()) adjustments.push_back(0);
      if (!token.empty() && !base::StringToDouble(token, &adjustments[i])) return false;
      ++i;
    }
    return true;
  };
  if (!adjustments_for(preset) || !adjustments_for(shape)) return {};
  auto number = [&](std::string_view text, double& result) {
    if (text.empty()) { result = 0; return true; }
    if (text == "width" || text == "height") { result = text == "width" ? width : height; return true; }
    if (text.front() == '@' || text.front() == '#') {
      const auto& values = text.front() == '@' ? guides : adjustments;
      size_t index;
      if (!base::StringToSizeT(text.substr(1), &index) || index >= values.size()) return false;
      result = values[index];
      return true;
    }
    return base::StringToDouble(text, &result) && std::isfinite(result);
  };
  if (auto* formulas = child("formulas"); formulas && path.contains('@')) for (const auto& f : formulas->children) {
    if (f->uri != shape->uri || f->Local() != "f") continue;
    auto eqn = f->Attr("eqn");
    auto terms = base::SplitStringPiece(eqn, base::kWhitespaceASCII, base::TRIM_WHITESPACE, base::SPLIT_WANT_NONEMPTY);
    double a, b, c;
    if (terms.size() < 2 || !number(terms[1], a)) return {};
    if (terms.size() == 4 && number(terms[2], b) && number(terms[3], c)) {
      if (terms[0] == "sum") a += b-c;
      else if (terms[0] == "prod" && c != 0) a = a*b/c;
      else return {};
    } else if (terms.size() != 2 || terms[0] != "val") return {};
    if (!std::isfinite(a)) return {};
    guides.push_back(a);
  }
  // VML permits omitted zeros and adjacent references, e.g. m@0,l@0@1.
  SkPathBuilder outline;
  double x = 0, y = 0;
  for (size_t pos = 0; pos < path.size();) {
    char command = path[pos++];
    if (base::IsAsciiWhitespace(command)) continue;
    if (command == 'e') break;
    if (command == 'x') { outline.close(); continue; }
    if (command != 'm' && command != 'l' && command != 'r') return {};
    std::vector<double> args;
    bool missing = true;
    while (pos < path.size() && !base::IsAsciiAlpha(path[pos])) {
      if (base::IsAsciiWhitespace(path[pos])) { ++pos; continue; }
      if (path[pos] == ',') {
        if (missing) args.push_back(0);
        missing = true;
        ++pos;
        continue;
      }
      size_t first = pos;
      if (path[pos] == '#' || path[pos] == '@' || path[pos] == '-' || path[pos] == '+') ++pos;
      while (pos < path.size() && (base::IsAsciiDigit(path[pos]) || path[pos] == '.')) ++pos;
      double value;
      if (first == pos || !number(std::string_view(path).substr(first, pos-first), value)) return {};
      args.push_back(value);
      missing = false;
    }
    if (missing) args.push_back(0);
    if (args.size() % 2 || (outline.isEmpty() && command != 'm')) return {};
    for (size_t j = 0; j < args.size(); j += 2) {
      x = command == 'r' ? x + args[j] : args[j];
      y = command == 'r' ? y + args[j+1] : args[j+1];
      const double px = rect.x() + (x-ox)*rect.width()/width, py = rect.y() + (y-oy)*rect.height()/height;
      if (!std::isfinite(px+py) || std::abs(px) > 1e6 || std::abs(py) > 1e6) return {};
      if (command == 'm' && j == 0) outline.moveTo(px, py);
      else outline.lineTo(px, py);
    }
  }
  polygon.path = outline.detach();
  if (polygon.path.isEmpty()) return {};
  return polygon;
}

CellBorder ReadWordBorder(Node* line, const WordTheme& theme) {
  const auto type = Val(line);
  if (type.empty()) return {};
  static constexpr std::pair<std::string_view, CellBorder::Kind> styles[] = {
      {"single", CellBorder::kSingle}, {"thick", CellBorder::kThick}, {"double", CellBorder::kDouble},
      {"triple", CellBorder::kTriple}, {"dashed", CellBorder::kDashed}, {"dashSmallGap", CellBorder::kDashed},
      {"dotted", CellBorder::kDotted}, {"dotDash", CellBorder::kDotDash}, {"dotDotDash", CellBorder::kDotDotDash},
      {"nil", CellBorder::kNil}, {"none", CellBorder::kAbsent}};
  const auto found = std::ranges::find(styles, type, [](const auto& item) { return item.first; });
  const auto kind = found == std::end(styles) ? CellBorder::kSingle : found->second;
  return {kind, Units(Val(line, "sz"), 1, 4, 2, 96), WordColor(line, Val(line, "color"), theme).value_or(0)};
}

int TablePercent(Node* width) {
  auto value = Val(width, "w");
  if (value.ends_with('%')) {
    double percent;
    if (base::StringToDouble(std::string_view(value).substr(0, value.size() - 1), &percent) && std::isfinite(percent))
      return static_cast<int>(std::round(std::clamp(percent, 0., 100.) * 50));
  }
  return Units(value, 1, 0, 0, 5000);
}

Node* TableChild(Node* parent, std::string_view child, std::string_view legacy = {}) {
  auto* value = First(parent, W, child);
  return value || legacy.empty() ? value : First(parent, W, legacy);
}

std::string TableStyle(Node* table, const Styles& styles) {
  auto id = Val(First(First(table, W, "tblPr"), W, "tblStyle"));
  return id.empty() ? styles.default_table : id;
}

// A cell-level content control occupies the same grid tracks as its enclosed cell.
std::vector<Node*> WordRowCells(Node* row) {
  std::vector<Node*> cells;
  for (const auto& child : row->children) {
    if (child->Is(W, "tc")) cells.push_back(child.get());
    else if (child->Is(W, "sdt")) {
      auto* content = child->First(W, "sdtContent");
      if (content) for (auto* cell : content->All(W, "tc")) cells.push_back(cell);
    }
  }
  return cells;
}

struct TableContext {
  explicit TableContext(Node* table, const Styles& styles) {
    auto* properties = table->First(W, "tblPr");
    sources.push_back(properties);
    auto id = TableStyle(table, styles);
    std::set<std::string> seen;
    while (!id.empty() && seen.insert(id).second && seen.size() <= 128) {
      auto it = styles.by_id.find(id);
      if (it == styles.by_id.end() || Val(it->second, "type") != "table") break;
      sources.push_back(it->second->First(W, "tblPr"));
      cell_styles.push_back(it->second);
      id = Val(it->second->First(W, "basedOn"));
    }
    for (auto it = cell_styles.rbegin(); it != cell_styles.rend(); ++it)
      for (auto* rule : (*it)->All(W, "tblStylePr"))
        regions[Val(rule, "type")].push_back(rule);
    if (auto* columns = table->First(W, "tblGrid")) logical_columns = columns->All(W, "gridCol").size();
    fixed = Val(Property("tblLayout"), "type") == "fixed";
    if (!regions.empty()) IndexRows(table);
  }

  Node* Property(std::string_view name, std::string_view child = {}, std::string_view legacy = {}) const {
    for (auto* source : sources) {
      auto* value = First(source, W, name);
      if (!child.empty()) value = TableChild(value, child, legacy);
      if (value) return value;
    }
    return nullptr;
  }

  void IndexRows(Node* container) {
    for (const auto& child : container->children) {
      if (child->Is(W, "tr")) {
        auto* props = child->First(W, "trPr");
        if (First(props, W, "del")) continue;
        last_row = child.get();
        int width = Units(Val(First(props, W, "gridBefore")), 1, 0, 0, 65535);
        for (auto* cell : WordRowCells(child.get()))
          width = std::min(1000000, width + Units(Val(First(cell->First(W, "tcPr"), W, "gridSpan")), 1, 1, 1, 65535));
        logical_columns = std::max(logical_columns, width + Units(Val(First(props, W, "gridAfter")), 1, 0, 0, 65535));
      } else if (IsAlternate(*child) || child->process_content) {
        if (auto* branch = child->process_content ? child.get() : SelectBranch(*child)) IndexRows(branch);
      } else if (child->Is(W, "sdt") || child->Is(W, "sdtContent") || child->Is(W, "customXml") ||
                 child->Is(W, "ins") || child->Is(W, "moveTo")) IndexRows(child.get());
    }
  }

  static bool Condition(Node* flags, std::string_view name, size_t bit, bool fallback) {
    const auto value = Val(flags, name);
    if (!value.empty()) return On(value);
    const auto bits = Val(flags);
    if (bits.size() != 12 || bits.find_first_not_of("01") != bits.npos) return fallback;
    static constexpr std::array names{"firstRow", "lastRow", "firstColumn", "lastColumn",
        "oddVBand", "evenVBand", "oddHBand", "evenHBand", "firstRowFirstColumn",
        "firstRowLastColumn", "lastRowFirstColumn", "lastRowLastColumn"};
    if (std::ranges::any_of(names, [&](auto key) { return !Val(flags, key).empty(); })) return fallback;
    return bits[bit] == '1';
  }

  static constexpr std::array corner_flags{"firstRowFirstColumn", "firstRowLastColumn",
                                            "lastRowFirstColumn", "lastRowLastColumn"};
  static constexpr std::array corner_regions{"nwCell", "neCell", "swCell", "seCell"};

  std::pair<Block, Run> Paragraph(Styles& styles, const std::string& id, Node* flags) {
    if (row_styles.empty()) return styles.Paragraph(id);
    auto corners = cell_corners;
    if (flags) for (size_t i = 0; i < corners.size(); ++i)
      corners[i] = allowed_corners[i] && Condition(flags, corner_flags[i], 8 + i, corners[i]);
    if (corners == cell_corners) return styles.Paragraph(id, row_styles, &paragraphs);
    std::vector<Node*> selected(row_styles.begin(), row_styles.begin() + before_corners);
    for (size_t i = 0; i < corners.size(); ++i) {
      auto it = regions.find(corner_regions[i]);
      if (corners[i] && it != regions.end()) selected.insert(selected.end(), it->second.begin(), it->second.end());
    }
    Styles::ParagraphCache local;
    return styles.Paragraph(id, selected, &local);
  }

  void SelectStyles(Node* row, Node* row_flags, Node* cell_flags, int column, int span) {
    if (cell_styles.empty()) return;
    Node* look = Property("tblLook");
    unsigned mask = 0;
    static constexpr std::array look_names{"firstRow", "lastRow", "firstColumn", "lastColumn", "noHBand", "noVBand"};
    if (!std::ranges::any_of(look_names, [&](auto key) { return !Val(look, key).empty(); }))
      base::HexStringToUInt(Val(look), &mask);
    auto enabled = [&](std::string_view name, unsigned bit) {
      auto value = Val(look, name);
      return value.empty() ? (mask & bit) != 0 : On(value);
    };
    const bool is_cell = column >= 0;
    bool use_first_row = enabled("firstRow", 0x20), use_first_col = enabled("firstColumn", 0x80);
    bool top = (use_first_row || !look) && Condition(row_flags, "firstRow", 0, use_first_row && row_index == 0);
    bool bottom = (enabled("lastRow", 0x40) || !look) &&
        Condition(row_flags, "lastRow", 1, enabled("lastRow", 0x40) && row == last_row);
    bool left = is_cell && (use_first_col || !look) && Condition(cell_flags, "firstColumn", 2, use_first_col && column == 0);
    bool right = is_cell && (enabled("lastColumn", 0x100) || !look) &&
        Condition(cell_flags, "lastColumn", 3, enabled("lastColumn", 0x100) && column + span == logical_columns);
    std::vector<Node*> selected(cell_styles.rbegin(), cell_styles.rend());
    auto apply = [&](std::string_view region) {
      auto it = regions.find(region);
      if (it != regions.end()) selected.insert(selected.end(), it->second.begin(), it->second.end());
    };
    apply("wholeTable");
    if (!top && !bottom && !enabled("noHBand", 0x200)) {
      int size = Units(Val(Property("tblStyleRowBandSize")), 1, 1, 1, 65535);
      bool odd = std::max(0, row_index - int(use_first_row)) / size % 2 == 0;
      if (Condition(row_flags, "oddHBand", 6, odd)) apply("band1Horz");
      if (Condition(row_flags, "evenHBand", 7, !odd)) apply("band2Horz");
    }
    if (is_cell && !left && !right && !enabled("noVBand", 0x400)) {
      int size = Units(Val(Property("tblStyleColBandSize")), 1, 1, 1, 65535);
      bool odd = std::max(0, column - int(use_first_col)) / size % 2 == 0;
      if (Condition(cell_flags, "oddVBand", 4, odd)) apply("band1Vert");
      if (Condition(cell_flags, "evenVBand", 5, !odd)) apply("band2Vert");
    }
    if (left) apply("firstCol");
    if (right) apply("lastCol");
    if (top) apply("firstRow");
    if (bottom) apply("lastRow");
    before_corners = selected.size();
    cell_corners = {top && left, top && right, bottom && left, bottom && right};
    const bool use_last_row = enabled("lastRow", 0x40), use_last_col = enabled("lastColumn", 0x100);
    allowed_corners = look ? std::array{use_first_row && use_first_col, use_first_row && use_last_col,
        use_last_row && use_first_col, use_last_row && use_last_col} : cell_corners;
    if (is_cell) for (size_t i = 0; i < cell_corners.size(); ++i) {
      const auto name = corner_flags[i];
      cell_corners[i] = allowed_corners[i] && Condition(cell_flags, name, 8 + i, Condition(row_flags, name, 8 + i, cell_corners[i]));
      if (cell_corners[i]) apply(corner_regions[i]);
    }
    if (selected != row_styles) {
      row_styles = std::move(selected);
      paragraphs.clear();
    }
  }

  Node* RowProperty(Node* direct, std::string_view key) const {
    if (auto* value = First(direct, W, key)) return value;
    for (auto it = row_styles.rbegin(); it != row_styles.rend(); ++it)
      if (auto* value = First((*it)->First(W, "trPr"), W, key)) return value;
    return nullptr;
  }

  Node* CellProperty(std::string_view key, std::string_view child = {}, std::string_view legacy = {}) const {
    for (auto it = row_styles.rbegin(); it != row_styles.rend(); ++it) {
      auto* value = First((*it)->First(W, "tcPr"), W, key);
      if (!child.empty()) value = TableChild(value, child, legacy);
      if (value) return value;
    }
    return nullptr;
  }

  struct CellWidth { int row, column, span, value; bool percent; };
  struct NestedCell {
    int column, span;
    std::shared_ptr<WordTableCell> cell;
  };
  struct Grid {
    std::shared_ptr<const WordTableCell> container;
    std::vector<NestedCell> children;
    std::vector<size_t> blocks;
    std::vector<int> edges;
    std::vector<CellWidth> requests;
    int columns = 0, width = 0, percent = 0, indent = 0;
    bool rtl = false;
    raw_ptr<Node> preferred = nullptr;
  };
  Grid grid;
  // Descendants finish parsing first. Resolve their grids in parent-first order.
  std::vector<Grid> grids;
  raw_ptr<std::vector<Grid>> pending = nullptr;
  std::shared_ptr<WordTableCell> current_container;
  gfx::Insets cell_insets;
  WordTableAlignment row_alignment = WordTableAlignment::kStart;
  int cell_span = 1;
  std::vector<CellWidth> cell_widths;
  bool fixed = false;

  void RequestWidth(int column, int span, Node* width) {
    if (!span || !width) return;
    auto type = Val(width, "type");
    const bool percent = type == "pct";
    if (!percent && !type.empty() && type != "dxa") return;
    int value = percent ? TablePercent(width) : TwipUnits(Val(width, "w"), 1, 0, 0, 491520);
    if (value) cell_widths.push_back({row_index, column, span, value, percent});
  }

  static void ApplyCellWidths(int columns, int available, std::vector<int>& edges,
                               const std::vector<CellWidth>& cell_widths, Node* table) {
    if (cell_widths.empty() || columns <= 0 || columns > 65535) return;
    int basis = edges.back() ? edges.back() : available;
    if (Val(table, "type") == "pct") basis = base::ClampRound(available * (TablePercent(table) / 5000.));
    else if (Val(table, "type") == "dxa") basis = TwipUnits(Val(table, "w"), 1, basis, 1, 491520);
    std::vector<int> widths(columns);
    for (size_t i = 1; i < edges.size(); ++i) widths[i - 1] = edges[i] - edges[i - 1];
    // A cell sets the width of its spanned grid columns on the first row.
    // Subsequent rows can increase the request; the table scales the final grid.
    size_t work = 0;
    for (const auto& [row, column, span, value, percent] : cell_widths) {
      if (column + span > columns) continue;
      int requested = percent ? base::ClampRound(basis * (value / 5000.)) : value;
      if (!requested) continue;
      if ((work += span) > 4000000) return;
      int64_t total = 0;
      for (int i = column; i < column + span; ++i) total += widths[i];
      if (row && total > 0) {
        if (requested > total) widths[column + span - 1] += requested - total;
        continue;
      }
      int64_t accumulated = 0;
      int previous = 0;
      for (int i = column; i < column + span; ++i) {
        accumulated += total ? widths[i] : 1;
        int edge = static_cast<int>(accumulated * requested / (total ? total : span));
        widths[i] = edge - previous;
        previous = edge;
      }
    }
    // Supply a grid width for unspecified columns, including newly added columns.
    int64_t used = 0;
    for (int width : widths) used += width;
    int missing = std::ranges::count(widths, 0);
    int fallback = missing && basis > used ? (basis - used) / missing : std::max(1, basis / columns);
    edges.resize(columns + 1);
    for (int i = 0; i < columns; ++i)
      edges[i + 1] = base::saturated_cast<int>(int64_t{edges[i]} + (widths[i] ? widths[i] : fallback));
  }

  void ResolveGrids(std::vector<Block>& blocks, int column_width) {
    for (auto& item : base::Reversed(grids)) {
      const int available = item.container ? item.container->Bounds(column_width).width() : column_width;
      auto& grid_edges = item.edges;
      TableContext::ApplyCellWidths(item.columns, available * 15, grid_edges, item.requests, item.preferred);
      for (size_t i : item.blocks) {
        auto& b = blocks[i];
        if (static_cast<size_t>(b.column + b.grid_span) >= grid_edges.size()) continue;
        b.grid_start = grid_edges[b.column];
        b.grid_end = grid_edges[b.column + b.grid_span];
        b.grid_total = grid_edges.back();
      }
      for (const auto& [column, span, cell] : item.children) {
        const bool gridded = size_t(column + span) < grid_edges.size() && grid_edges.back() > 0;
        cell->first = gridded ? grid_edges[column] : column;
        cell->last = gridded ? grid_edges[column + span] : column + span;
        cell->total = gridded ? grid_edges.back() : std::max(item.columns, column + span);
        cell->natural_twips = gridded ? grid_edges.back() : 0;
        cell->width = item.width;
        cell->percent = item.percent;
        cell->indent = item.indent;
        cell->rtl = item.rtl;
      }
    }
  }

  std::vector<Node*> sources;
  std::map<int, Node*> row_exceptions;
  std::vector<Node*> cell_styles;
  std::vector<Node*> row_styles;
  size_t before_corners = 0;
  std::array<bool, 4> cell_corners{}, allowed_corners{};
  std::map<std::string, std::vector<Node*>, std::less<>> regions;
  raw_ptr<Node> last_row = nullptr;
  int logical_columns = 0;
  bool header_prefix = true;
  int row_index = 0;
  Styles::ParagraphCache paragraphs;
  std::map<std::pair<int, int>, size_t> merges;
};

// A deleted paragraph mark joins the visible text, while the source paragraphs
// and their revision XML stay in place. The composite is a read-only review span.
void JoinDeletedMark(Model& model, size_t head) {
  auto& blocks = model.doc->blocks;
  Block& left = blocks[head];
  Block& right = blocks.back();
  const size_t offset = left.runs.size();
  const int links = static_cast<int>(left.link_targets.size());
  for (auto& run : right.runs) {
    run.origin += offset;
    if (run.bookmark_link >= 0) run.bookmark_link += links;
    left.original.push_back(run);
    left.runs.push_back(std::move(run));
  }
  for (auto& target : right.link_targets) left.link_targets.push_back(std::move(target));
  for (auto& [index, tip] : right.link_tips) left.link_tips.emplace(links + index, std::move(tip));
  left.floating_pictures.insert(left.floating_pictures.end(), right.floating_pictures.begin(), right.floating_pictures.end());
  const size_t picture_offset = left.pictures.size();
  for (auto pic : right.pictures) {
    pic.before_run += offset;
    left.pictures.push_back(std::move(pic));
  }
  for (auto tab : right.position_tabs) {
    tab.before_run += offset;
    tab.before_picture += picture_offset;
    left.position_tabs.push_back(tab);
  }
  for (auto& polygon : right.polygons) left.polygons.push_back(std::move(polygon));
  static_cast<ParagraphFormat&>(left) = static_cast<const ParagraphFormat&>(right);
  left.original_alignment = left.alignment;
  left.ends_section = right.ends_section;
  left.editable = false;
  auto& binding = model.bindings[head];
  const auto& next = model.bindings.back();
  binding.joined_paragraphs.push_back(next.container);
  binding.leaves.insert(binding.leaves.end(), next.leaves.begin(), next.leaves.end());
  model.bindings.pop_back();
  blocks.pop_back();
}

// Bound rich text is stored as escaped XML in a custom XML leaf or attribute.
constexpr std::string_view kFlatPackage = "http://schemas.microsoft.com/office/2006/xmlPackage";

Node* RichDocumentBody(XmlPart& xml) {
  auto* doc = xml.root.get();
  if (doc && doc->uri == kFlatPackage && doc->Local() == "package") {
    for (const auto& part : doc->children) {
      if (part->uri != kFlatPackage || part->Local() != "part" ||
          ExtensionAttribute(part.get(), kFlatPackage, "contentType") !=
              "application/vnd.openxmlformats-officedocument.wordprocessingml.document.main+xml") continue;
      for (const auto& data : part->children)
        if (data->uri == kFlatPackage && data->Local() == "xmlData")
          return First(data->First(W, "document"), W, "body");
    }
    return nullptr;
  }
  return doc && doc->Is(W, "document") ? doc->First(W, "body") : nullptr;
}

// Separate package relationships cannot be transplanted with a paragraph.
// Leave such payloads (and their cached controls) intact.
bool RichParagraphs(Node* container, bool document_body) {
  if (!container) return false;
  auto formatting = [](auto& self, const Node& n) -> bool {
    if (n.name.empty()) return true;
    if (Namespace(n.uri) != W || n.Local().ends_with("Change") || n.Is(W, "sectPr") ||
        n.Is(W, "ins") || n.Is(W, "del") || n.Is(W, "moveFrom") || n.Is(W, "moveTo")) return false;
    for (const auto& a : n.attrs) if (Namespace(a.uri) == Ns::kOfficeRel) return false;
    return std::ranges::all_of(n.children, [&](const auto& child) { return self(self, *child); });
  };
  for (const auto& p : container->children) {
    if (p->name.empty() || (document_body && p->Is(W, "sectPr"))) continue;
    if (!p->Is(W, "p")) return false;
    for (const auto& run : p->children) {
      if (run->name.empty()) continue;
      if (run->Is(W, "pPr") && formatting(formatting, *run)) continue;
      if (!run->Is(W, "r")) return false;
      for (const auto& child : run->children)
        if (!child->name.empty() && !child->Is(W, "t") && !child->Is(W, "br") && !child->Is(W, "cr") &&
            !child->Is(W, "tab") && !(child->Is(W, "rPr") && formatting(formatting, *child))) return false;
    }
  }
  return true;
}

bool SameRichNode(const Node& a, const Node& b) {
  if (a.uri != b.uri || a.Local() != b.Local() || a.text != b.text) return false;
  auto relevant = [](const Attribute& attr) { return attr.uri != "http://www.w3.org/2000/xmlns/"; };
  if (std::ranges::count_if(a.attrs, relevant) != std::ranges::count_if(b.attrs, relevant)) return false;
  for (const auto& attr : a.attrs) {
    if (!relevant(attr)) continue;
    if (std::ranges::none_of(b.attrs, [&](const auto& other) {
          return attr.uri == other.uri && attr.value == other.value &&
              std::string_view(attr.name).substr(attr.name.rfind(':') + 1) ==
              std::string_view(other.name).substr(other.name.rfind(':') + 1);
        })) return false;
  }
  auto visible = [&](const auto& child) {
    return !child->name.empty() || a.Is(W, "t") || !base::TrimWhitespaceASCII(child->text, base::TRIM_ALL).empty();
  };
  auto left = a.children.begin(), right = b.children.begin();
  for (;;) {
    left = std::find_if(left, a.children.end(), visible);
    right = std::find_if(right, b.children.end(), visible);
    if (left == a.children.end() || right == b.children.end())
      return left == a.children.end() && right == b.children.end();
    if (!SameRichNode(**left++, **right++)) return false;
  }
}

bool CopyRichParagraphs(Node* from, Node* to, std::vector<std::unique_ptr<Node>>* retired = nullptr) {
  const auto paragraphs = from->All(W, "p");
  const auto previous = to->All(W, "p");
  if (!paragraphs.empty() && std::ranges::equal(paragraphs, previous,
      [](Node* a, Node* b) { return SameRichNode(*a, *b); })) return false;
  for (auto* old : previous) {
    auto removed = to->Take(old);
    if (retired) retired->push_back(std::move(removed));
  }
  auto* section = to->First(W, "sectPr");
  for (auto* paragraph : paragraphs) {
    auto copy = paragraph->Clone();
    for (Node* parent = from; parent; parent = parent->parent) InheritWordNamespaces(*copy, *parent);
    to->Insert(std::move(copy), section);
  }
  if (paragraphs.empty()) to->Add("p", section);
  return true;
}

bool ReadBoundRichText(Model& model, Node* control) {
  auto* properties = control->First(W, "sdtPr");
  auto* mapping = FormMapping(properties);
  if (!mapping) return false;
  if (!First(properties, W, "richText") && !First(properties, W, "docPartObj") && !First(properties, W, "docPartList")) {
    // richText is the default when no other content-control type is present.
    constexpr std::string_view common = " alias tag id lock placeholder showingPlcHdr rPr temporary dataBinding ";
    for (const auto& child : properties->children)
      if (!child->name.empty() && !common.contains(" " + std::string(child->Local()) + " ")) return false;
  }
  auto* content = control->First(W, "sdtContent");
  if (!RichParagraphs(content, false)) return false;
  auto target = ResolveFormMapping(model, mapping);
  if (!target) return false;
  const auto value = target->Value();
  if (!model.AccountText(value.size())) return false;
  std::unique_ptr<XmlPart> payload;
  const auto trimmed = base::TrimWhitespaceASCII(value, base::TRIM_LEADING);
  const bool markup = trimmed.starts_with('<');
  if (markup) payload = XmlPart::Parse(value, kMaxDocumentBlocks);
  else {
    const std::string envelope = "<pkg:package xmlns:pkg=\"" + std::string(kFlatPackage) +
        "\"><pkg:part pkg:name=\"/_rels/.rels\" pkg:contentType=\"application/vnd.openxmlformats-package.relationships+xml\">"
        "<pkg:xmlData><Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
        "<Relationship Id=\"rId1\" Type=\"" +
        (content->uri.starts_with("http://purl.") ? std::string("http://purl.oclc.org/ooxml/officeDocument/relationships") :
                                                 std::string("http://schemas.openxmlformats.org/officeDocument/2006/relationships")) +
        "/officeDocument\" Target=\"word/document.xml\"/></Relationships></pkg:xmlData></pkg:part>"
        "<pkg:part pkg:name=\"/word/document.xml\" pkg:contentType=\"application/vnd.openxmlformats-officedocument.wordprocessingml.document.main+xml\">"
        "<pkg:xmlData><w:document xmlns:w=\"" + content->uri +
        "\"><w:body/></w:document></pkg:xmlData></pkg:part></pkg:package>";
    payload = XmlPart::Parse(envelope, 128);
  }
  Node* body = payload ? RichDocumentBody(*payload) : nullptr;
  if (!body || body->uri != content->uri || !RichParagraphs(body, true)) return false;
  if (!markup) body->Add("p")->Add("r")->Add("t")->SetText(value, true);
  else if (!body->First(W, "p")) body->Add("p", body->First(W, "sectPr"));
  bool refreshed = CopyRichParagraphs(body, content);
  if (auto* showing = properties->First(W, "showingPlcHdr"); showing && !value.empty()) {
    properties->Take(showing);
    refreshed = true;
  }
  model.rich_controls.emplace(control, Model::RichBinding{std::move(*target), std::move(payload), body});
  if (refreshed && !model.package->signed_package) {
    model.doc->refresh_bound_controls = true;
    if (model.saving) model.modified.insert(model.package->main);
  }
  return WritableForm(model, control, mapping);
}

// Project the import into a separate tree. Saving the host retains its original
// relationship and package part, including content outside the display subset.
// Import displayable RTF text without executing fields or following links.
// Group state also scopes the ANSI code page and Unicode fallback count.
bool ReadChunkText(std::string_view input, bool rtf, Model& model, Node& body) {
  struct State { bool bold = false, italic = false, underline = false, skip = false; int page = 1252, uc = 1; };
  State state;
  std::vector<State> stack;
  Node* paragraph = nullptr;
  std::string ansi;
  std::u16string text;
  auto decode = [&] {
    if (ansi.empty()) return true;
    std::u16string decoded;
    const auto codec = state.page == 65001 ? "UTF-8" : "windows-" + base::NumberToString(state.page);
    if (!base::CodepageToUTF16(ansi, codec.c_str(), base::OnStringConversionError::SUBSTITUTE, &decoded)) return false;
    text += decoded;
    ansi.clear();
    return true;
  };
  auto flush = [&] {
    if (!decode()) return false;
    if (text.empty()) return true;
    if ((model.imported_word_nodes += 7) > kMaxDocumentBlocks * 4) return false;
    if (!paragraph) paragraph = body.Add("p");
    auto* run = paragraph->Add("r");
    if (state.bold || state.italic || state.underline) {
      auto* props = run->Add("rPr");
      if (state.bold) props->Add("b");
      if (state.italic) props->Add("i");
      if (state.underline) props->Add("u")->SetAttr("w:val", "single", body.uri);
    }
    run->Add("t")->SetText(base::UTF16ToUTF8(text), true);
    text.clear();
    return true;
  };
  auto boundary = [&](bool newline) {
    if (!flush() || (model.imported_word_nodes += 3) > kMaxDocumentBlocks * 4) return false;
    if (!paragraph) paragraph = body.Add("p");
    if (newline) paragraph = nullptr;
    else paragraph->Add("r")->Add("br");
    return true;
  };
  if (!rtf) {
    std::u16string chars;
    const char* codec = input.starts_with("\xff\xfe") ? "UTF-16LE" : input.starts_with("\xfe\xff") ? "UTF-16BE" : nullptr;
    if (codec) input.remove_prefix(2);
    else {
      if (input.starts_with("\xef\xbb\xbf")) input.remove_prefix(3);
      codec = base::IsStringUTF8(input) ? "UTF-8" : "windows-1252";
    }
    if (!base::CodepageToUTF16(input, codec, base::OnStringConversionError::FAIL, &chars)) return false;
    for (size_t i = 0; i < chars.size(); ++i) {
      if (chars[i] == u'\r' || chars[i] == u'\n') {
        if (chars[i] == u'\r' && i + 1 < chars.size() && chars[i + 1] == u'\n') ++i;
        if (!boundary(true)) return false;
      } else text += chars[i];
    }
    return flush();
  }
  if (!input.starts_with("{\\rtf")) return false;
  struct Picture {
    size_t depth;
    std::string bytes;
    bool png = false, jpeg = false, valid = true;
    int nibble = -1, width = 0, height = 0, scale_x = 100, scale_y = 100;
  };
  constexpr size_t max_picture_bytes = 32 * 1024 * 1024;
  std::optional<Picture> picture;
  auto emit_picture = [&](Picture& pic) {
    if (!pic.valid || pic.nibble >= 0 ||
        !((pic.png && pic.bytes.starts_with("\x89PNG\r\n\x1a\n")) ||
          (pic.jpeg && pic.bytes.starts_with("\xff\xd8")))) return true;
    auto size = EncodedPictureSize(pic.bytes);
    if (size.IsEmpty()) return true;
    double w = pic.width > 0 ? pic.width / 15. : size.width();
    double h = pic.height > 0 ? pic.height / 15. : size.height();
    if (pic.width > 0 && pic.height <= 0) h = w * size.height() / size.width();
    if (pic.height > 0 && pic.width <= 0) w = h * size.width() / size.height();
    size = gfx::Size(std::clamp(base::ClampRound(w * pic.scale_x / 100.), 1, 8192),
                     std::clamp(base::ClampRound(h * pic.scale_y / 100.), 1, 8192));
    if ((model.imported_word_nodes += 3) > kMaxDocumentBlocks * 4) return false;
    auto& assets = model.doc->imported_pictures->parts;
    auto key = std::string(1, '\x1f') + "rtf/" + base::NumberToString(assets.size());
    assets.emplace(key, std::move(pic.bytes));
    if (!paragraph) paragraph = body.Add("p");
    model.imported_word_pictures.emplace(paragraph->Add("r")->Add("drawing"), InlinePicture{key, size, {}});
    return true;
  };
  int fallback = 0;
  auto byte = [&](char c) { if (fallback) --fallback; else if (!state.skip) ansi += c; };
  for (size_t i = 0; i < input.size();) {
    char c = input[i++];
    if (c == '{' || c == '}') {
      if (!flush()) return false;
      fallback = 0;
      if (c == '{') {
        if (stack.size() >= 256) return false;
        stack.push_back(state);
      } else {
        if (stack.empty()) return false;
        if (picture && picture->depth == stack.size()) {
          if (!emit_picture(*picture)) return false;
          picture.reset();
        }
        state = stack.back();
        stack.pop_back();
        if (stack.empty()) return true;
      }
      continue;
    }
    if (c == '\r' || c == '\n') continue;
    const bool picture_data = picture && picture->depth == stack.size();
    if (c != '\\') {
      if (!picture_data) byte(c);
      else if (picture->valid && !base::IsAsciiWhitespace(c)) {
        if (!base::IsHexDigit(c) || picture->bytes.size() >= max_picture_bytes) picture->valid = false;
        else {
          int digit = base::HexDigitToInt(c);
          if (picture->nibble < 0) picture->nibble = digit;
          else { picture->bytes += static_cast<char>((picture->nibble << 4) | digit); picture->nibble = -1; }
        }
      }
      continue;
    }
    if (i >= input.size()) return false;
    c = input[i++];
    if (c == '\'') {
      unsigned value;
      if (i + 2 > input.size() || !base::HexStringToUInt(input.substr(i, 2), &value)) return false;
      i += 2;
      byte(static_cast<char>(value));
      continue;
    }
    if (!base::IsAsciiAlpha(c)) {
      if (c == '*') state.skip = true;
      else if (c == '\\' || c == '{' || c == '}') byte(c);
      else if (c == '~' || c == '_' || c == '-') {
        if (fallback) --fallback;
        else if (!state.skip) { if (!decode()) return false; text += c == '~' ? u'\u00a0' : c == '_' ? u'\u2011' : u'\u00ad'; }
      }
      continue;
    }
    size_t word_start = i - 1;
    while (i < input.size() && base::IsAsciiAlpha(input[i])) ++i;
    auto word = input.substr(word_start, i - word_start);
    size_t start = i;
    if (i < input.size() && input[i] == '-') ++i;
    while (i < input.size() && base::IsAsciiDigit(input[i])) ++i;
    int value = 1;
    if (start != i && !base::StringToInt(input.substr(start, i - start), &value)) return false;
    if (i < input.size() && input[i] == ' ') ++i;
    if (word == "bin") {
      if (value < 0 || size_t(value) > input.size() - i) return false;
      if (picture_data && picture->valid) {
        if (picture->nibble >= 0 || size_t(value) > max_picture_bytes - picture->bytes.size()) picture->valid = false;
        else picture->bytes.append(input.substr(i, value));
      }
      i += value;
      continue;
    }
    if (picture_data) {
      if (word == "pngblip") picture->png = true;
      else if (word == "jpegblip") picture->jpeg = true;
      else if (word == "picwgoal") picture->width = value;
      else if (word == "pichgoal") picture->height = value;
      else if (word == "picscalex") picture->scale_x = value;
      else if (word == "picscaley") picture->scale_y = value;
    }
    if (state.skip) {
      if (word == "shppict" && !stack.empty() && !stack.back().skip) state.skip = false;
      continue;
    }
    if (fallback) { --fallback; continue; }
    if (word == "fonttbl" || word == "colortbl" || word == "stylesheet" || word == "info" ||
        word == "pict" || word == "nonshppict" || word == "object" || word == "fldinst" || word == "header" || word == "footer" ||
        word == "listtable" || word == "listoverridetable" || word == "filetbl" || word == "datastore") {
      if (!flush()) return false;
      if (word == "pict" && !stack.empty()) picture.emplace(Picture{stack.size(), {}});
      state.skip = true;
    } else if (word == "u") {
      if (!decode()) return false;
      text += static_cast<char16_t>(value);
      fallback = state.uc;
    } else if (word == "uc") state.uc = std::clamp(value, 0, 255);
    else if (word == "ansicpg") { if (!decode()) return false; state.page = value; }
    else if (word == "b" || word == "i" || word == "ul" || word == "ulnone" || word == "plain") {
      if (!flush()) return false;
      if (word == "b") state.bold = value != 0;
      else if (word == "i") state.italic = value != 0;
      else if (word == "plain") state.bold = state.italic = state.underline = false;
      else state.underline = word == "ul" && value != 0;
    } else if (word == "par" || word == "line") { if (!boundary(word == "par")) return false; }
    else {
      static constexpr auto characters = base::MakeFixedFlatMap<std::string_view, char16_t>({
          {"bullet", u'•'}, {"emdash", u'—'}, {"endash", u'–'}, {"ldblquote", u'“'},
          {"lquote", u'‘'}, {"rdblquote", u'”'}, {"rquote", u'’'}, {"tab", u'\t'}});
      if (auto it = characters.find(word); it != characters.end()) {
        if (!decode()) return false;
        text += it->second;
      }
    }
  }
  return false;
}

#if defined(CROFFICE_ENABLE_MHTML_IMPORT)
struct ChunkArchive {
  std::string html, charset;
  struct Image { std::string bytes, key; gfx::Size size; };
  std::map<std::string, Image> images;

  bool Read(const std::string& bytes) {
    using Stream = std::unique_ptr<CamelStream, decltype(&g_object_unref)>;
    Stream input(camel_stream_mem_new_with_buffer(bytes.data(), bytes.size()), g_object_unref);
    std::unique_ptr<CamelMimePart, decltype(&g_object_unref)> root(camel_mime_part_new(), g_object_unref);
    if (!camel_data_wrapper_construct_from_stream_sync(CAMEL_DATA_WRAPPER(root.get()), input.get(), nullptr, nullptr))
      return false;
    size_t remaining = 32u << 20, count = 0;
    auto visit = [&](auto& self, CamelMimePart* part, bool body, unsigned depth) -> bool {
      if (!part || depth > 32 || ++count > 8192) return false;
      auto* content = camel_medium_get_content(CAMEL_MEDIUM(part));
      auto* type = camel_mime_part_get_content_type(part);
      if (!content || !type) return true;
      if (CAMEL_IS_MULTIPART(content)) {
        auto* multi = CAMEL_MULTIPART(content);
        const char* start = camel_content_type_param(type, "start");
        std::string_view wanted = start ? start : "";
        if (wanted.starts_with('<') && wanted.ends_with('>')) wanted = wanted.substr(1, wanted.size() - 2);
        for (guint i = 0; i < camel_multipart_get_number(multi); ++i) {
          auto* child = camel_multipart_get_part(multi, i);
          const char* id = child ? camel_mime_part_get_content_id(child) : nullptr;
          if (!self(self, child, body && (wanted.empty() || (id && wanted == id)), depth + 1)) return false;
        }
        return true;
      }
      bool document = body && html.empty() && (camel_content_type_is(type, "text", "html") ||
                                               camel_content_type_is(type, "application", "xhtml+xml"));
      const char* cid = camel_mime_part_get_content_id(part);
      if (!document && (!cid || !camel_content_type_is(type, "image", "*") || images.contains(cid))) return true;
      Stream output(camel_stream_mem_new(), g_object_unref);
      if (camel_data_wrapper_decode_to_stream_sync(content, output.get(), nullptr, nullptr) < 0) return false;
      const auto* buffer = camel_stream_mem_get_byte_array(CAMEL_STREAM_MEM(output.get()));
      if (!buffer || !buffer->len) return true;
      if (buffer->len > remaining) return false;
      remaining -= buffer->len;
      std::string decoded(reinterpret_cast<const char*>(buffer->data), buffer->len);
      if (document) {
        html = std::move(decoded);
        if (const char* encoding = camel_content_type_param(type, "charset")) charset = encoding;
      } else {
        auto& image = images[cid];
        image.size = EncodedPictureSize(decoded);
        image.bytes = std::move(decoded);
      }
      return true;
    };
    return visit(visit, root.get(), true, 0) && !html.empty();
  }
};
#endif

std::unique_ptr<Node> ReadWordChunk(Model& model, Node& anchor, Styles& styles) {
  auto link = model.links.find(anchor.Attr("id", Ns::kOfficeRel));
  if (link == model.links.end() || !(link->second.Is("aFChunk") || link->second.Is("afChunk"))) return {};
  const auto& path = link->second.target;
  const auto type = model.package->Type(path);
#if defined(CROFFICE_ENABLE_MHTML_IMPORT)
  const bool mime = type == "message/rfc822";
#else
  constexpr bool mime = false;
#endif
  const bool html = mime || type == "text/html" || type == "application/xhtml+xml";
  const bool plain = type == "text/plain", rtf = type == "application/rtf" || type == "text/rtf";
  if (!plain && !rtf && !html && type != "application/vnd.openxmlformats-officedocument.wordprocessingml.document") return {};
  const size_t size = model.package->data->PartSize(path);
  if (model.imported_word_nodes >= kMaxDocumentBlocks * 4 || !size || size > (32u << 20) || size > (64u << 20) - model.imported_word_bytes) return {};
  model.imported_word_bytes += size;
  std::string storage;
  const auto* bytes = model.package->data->ReadPart(path, storage);
  if (!bytes) return {};
  auto body = std::make_unique<Node>();
  body->name = "w:body";
  body->uri = anchor.uri;
  if (plain || rtf) {
    if (!ReadChunkText(*bytes, rtf, model, *body)) return {};
    return body;
  }
  if (!html) {
    auto data = Package::OpenEmbedded(*bytes);
    if (!data) return {};
    Package embedded(*data);
    if (!embedded.Load()) return {};
    auto* document = embedded.Part(embedded.main);
    auto* imported = document && document->Is(W, "document") ? First(document, W, "body") : nullptr;
    if (!imported) return {};
    Relationships links;
    if (!embedded.ReadLinks(embedded.main, links)) links.clear();
    auto& assets = model.doc->imported_pictures->parts;
    auto retain = [&](const std::string& part) -> std::string {
      if (part.empty()) return {};
      const std::string key = std::string(1, '\x1f') + "docx/" + base::NumberToString(path.size()) + "/" + path + part;
      if (assets.contains(key)) return key;
      const size_t length = data->PartSize(part);
      if (!length || length > (32u << 20) || length > (64u << 20) - model.imported_word_bytes) return {};
      std::string buffer;
      const auto* image = data->ReadPart(part, buffer);
      if (!image) return {};
      model.imported_word_bytes += length;
      if (image == &buffer) assets.emplace(key, std::move(buffer));
      else assets.emplace(key, *image);
      return key;
    };
    struct Drawing { raw_ptr<Node> source, target; Model::ImportedImageParts parts; };
    std::vector<Drawing> drawings;
    std::map<Node*, std::string> hyperlinks;
    auto count_children = [&](auto& self, const Node& node) -> bool {
      if (node.children.size() > kMaxDocumentBlocks * 4 - model.imported_word_nodes) return false;
      model.imported_word_nodes += node.children.size();
      return std::ranges::all_of(node.children, [&](const auto& child) { return self(self, *child); });
    };
    // Keep structural and direct formatting. Package-local identifiers and fields
    // from another document must not bind to similarly named host objects.
    auto copy = [&](auto& self, const Node& in, Node& out) -> bool {
      for (const auto& child : in.children) {
        if (++model.imported_word_nodes > kMaxDocumentBlocks * 4) return false;
        if (child->process_content || IsAlternate(*child)) {
          auto* branch = child->process_content ? child.get() : SelectBranch(*child, &embedded, &links);
          if (branch && !self(self, *branch, out)) return false;
          continue;
        }
        if (Namespace(child->uri) != W) continue;
        const auto name = child->Local();
        constexpr std::string_view elements = " p r t br tab tbl tr tc pPr rPr tblPr tblGrid gridCol trPr tcPr b bCs i iCs color sz szCs rFonts u highlight strike vertAlign jc spacing ind tblW tcW tblBorders top bottom left right insideH insideV gridSpan vMerge ";
        if (name == "drawing") {
          auto* shape = WordPictureFrame(child.get());
          auto* pic = DrawingPicture(First(First(shape, A, "graphic"), A, "graphicData"));
          if (!pic) continue;
          auto* blip = First(DrawingChild(pic, "blipFill", pic->uri), A, "blip");
          Model::ImportedImageParts parts{retain(EmbeddedImage(embedded, links, blip, false)),
                                          retain(EmbeddedSvg(embedded, links, blip))};
          if (parts.bitmap.empty() && parts.svg.empty()) continue;
          if (!count_children(count_children, *child)) return false;
          drawings.push_back({child.get(), out.Add("drawing"), std::move(parts)});
        } else if (name == "hyperlink") {
          Node* parent = &out;
          if (const auto* target = ExternalHyperlinkTarget(links, Attr(child.get(), "id", Ns::kOfficeRel))) {
            parent = out.Add("hyperlink");
            parent->attrs = child->attrs;
            hyperlinks.emplace(parent, *target);
          }
          if (!self(self, *child, *parent)) return false;
        } else if (name == "sdt" || name == "sdtContent" || name == "ins") {
          if (!self(self, *child, out)) return false;
        } else if (elements.contains(" " + std::string(name) + " ")) {
          auto* node = out.Add(name);
          node->attrs = child->attrs;
          if (name == "t") node->SetText(child->Value(), true);
          else if (!self(self, *child, *node)) return false;
        }
      }
      return true;
    };
    if (!copy(copy, *imported, *body)) return {};
    model.imported_hyperlinks.merge(hyperlinks);
    for (auto& [source, target, parts] : drawings) {
      target->children = std::move(source->children);
      for (auto& child : target->children) child->parent = target;
      model.imported_drawing_parts.emplace(target, std::move(parts));
    }
    return body;
  }
  const char* encoding = nullptr;
#if defined(CROFFICE_ENABLE_MHTML_IMPORT)
  ChunkArchive archive;
  if (mime) {
    if (!archive.Read(*bytes)) return {};
    bytes = &archive.html;
    if (!archive.charset.empty()) encoding = archive.charset.c_str();
  }
#endif
  if (!encoding && base::IsStringUTF8(*bytes)) encoding = "UTF-8";
  xmlDoc* parsed = type == "application/xhtml+xml" ?
      xmlReadMemory(bytes->data(), bytes->size(), nullptr, encoding, XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING) :
      htmlReadMemory(bytes->data(), bytes->size(), nullptr, encoding, HTML_PARSE_NONET | HTML_PARSE_NOERROR | HTML_PARSE_NOWARNING);
  std::unique_ptr<xmlDoc, decltype(&xmlFreeDoc)> document(parsed, xmlFreeDoc);
  if (!document) return {};
  struct Font { bool bold = false, italic = false, underline = false; };
  std::vector<int> html_lists;
  auto html_nodes = [&](auto& self, xmlNode* source, Node* container, Node*& paragraph, Font font) -> bool {
    for (; source; source = source->next) {
      if (++model.imported_word_nodes > kMaxDocumentBlocks * 4) return false;
      if (source->type == XML_TEXT_NODE && source->content) {
        std::string_view value(reinterpret_cast<const char*>(source->content));
        if (!paragraph && base::TrimWhitespaceASCII(value, base::TRIM_ALL).empty()) continue;
        if (!paragraph) paragraph = container->Add("p");
        std::string text;
        for (char c : value) {
          if (base::IsAsciiWhitespace(c)) {
            if ((text.empty() ? !paragraph->children.empty() : text.back() != ' ')) text += ' ';
          } else text += c;
        }
        if (text.empty()) continue;
        auto* run = paragraph->Add("r");
        if (font.bold || font.italic || font.underline) {
          auto* props = run->Add("rPr");
          if (font.bold) props->Add("b");
          if (font.italic) props->Add("i");
          if (font.underline) props->Add("u")->SetAttr("w:val", "single", body->uri);
        }
        run->Add("t")->SetText(std::move(text), true);
        continue;
      }
      if (source->type != XML_ELEMENT_NODE) continue;
      std::string_view tag(reinterpret_cast<const char*>(source->name));
      if (tag == "script" || tag == "style" || tag == "head" || tag == "template") continue;
#if defined(CROFFICE_ENABLE_MHTML_IMPORT)
      if (mime && tag == "img") {
        auto attr = [&](const char* name) {
          xmlChar* value = xmlGetProp(source, reinterpret_cast<const xmlChar*>(name));
          std::string result = value ? reinterpret_cast<const char*>(value) : "";
          xmlFree(value);
          return result;
        };
        const auto src = attr("src");
        if (!base::StartsWith(src, "cid:", base::CompareCase::INSENSITIVE_ASCII)) continue;
        auto it = archive.images.find(base::UnescapeBinaryURLComponent(std::string_view(src).substr(4)));
        if (it == archive.images.end() || it->second.size.IsEmpty()) continue;
        auto& image = it->second;
        if (image.key.empty()) {
          auto& assets = model.doc->imported_pictures;
          image.key = std::string(1, '\x1f') + "mhtml/" + base::NumberToString(assets->parts.size());
          assets->parts.emplace(image.key, std::move(image.bytes));
        }
        const int width = Units(attr("width"), 1, 0, 0, 8192), height = Units(attr("height"), 1, 0, 0, 8192);
        const double aspect = double(image.size.width()) / image.size.height();
        gfx::Size size(width ? width : std::clamp(base::ClampRound(height ? height * aspect : image.size.width()), 1, 8192),
                       height ? height : std::clamp(base::ClampRound(width ? width / aspect : image.size.height()), 1, 8192));
        if (!paragraph) paragraph = container->Add("p");
        auto* drawing = paragraph->Add("r")->Add("drawing");
        model.imported_word_pictures.emplace(drawing, InlinePicture{image.key, size, base::UTF8ToUTF16(attr("alt"))});
        continue;
      }
#endif
      if (tag == "ol" || tag == "ul") {
        paragraph = nullptr;
        while (styles.next_html_list > 0 && styles.numbers.contains(styles.next_html_list)) --styles.next_html_list;
        if (styles.next_html_list <= 0) return false;
        const int id = styles.next_html_list--;
        const int level = std::min<size_t>(html_lists.size(), 8);
        auto& list = model.doc->list_levels[{id, level}];
        list.start = 1;
        list.format = tag == "ol" ? "decimal" : "bullet";
        list.pattern = tag == "ol" ? u"%" + base::NumberToString16(level + 1) + u"." : u"•";
        if (auto* start = xmlGetProp(source, BAD_CAST "start")) {
          int value;
          if (base::StringToInt(reinterpret_cast<const char*>(start), &value)) list.start = value;
          xmlFree(start);
        }
        html_lists.push_back(id);
        if (!self(self, source->children, container, paragraph, font)) return false;
        html_lists.pop_back();
        paragraph = nullptr;
        continue;
      }
      if (tag == "li" && !html_lists.empty()) {
        const auto first = container->children.size();
        paragraph = nullptr;
        if (!self(self, source->children, container, paragraph, font)) return false;
        auto* item = first < container->children.size() ? container->children[first].get() : nullptr;
        if (!item || !item->Is(W, "p") || First(item->First(W, "pPr"), W, "numPr")) item = container->Add("p", item);
        auto* props = item->First(W, "pPr");
        if (!props) props = item->Add("pPr", item->children.empty() ? nullptr : item->children.front().get());
        auto* num = props->Add("numPr");
        const int level = std::min<size_t>(html_lists.size() - 1, 8);
        num->Add("ilvl")->SetAttr("w:val", base::NumberToString(level), body->uri);
        num->Add("numId")->SetAttr("w:val", base::NumberToString(html_lists.back()), body->uri);
        auto* indent = props->Add("ind");
        indent->SetAttr("w:left", base::NumberToString(720 * (level + 1)), body->uri);
        indent->SetAttr("w:hanging", "360", body->uri);
        paragraph = nullptr;
        continue;
      }
      if (tag == "table") {
        paragraph = nullptr;
        for (auto* item = source->children; item; item = item->next) {
          if (item->type != XML_ELEMENT_NODE || std::string_view(reinterpret_cast<const char*>(item->name)) != "caption") continue;
          Node* caption = container->Add("p");
          if (!self(self, item->children, container, caption, font)) return false;
        }
        auto* table = container->Add("tbl");
        auto* grid = table->Add("tblGrid");
        int columns = 0;
        auto named = [](xmlNode* node, std::string_view name) {
          return node && node->type == XML_ELEMENT_NODE && reinterpret_cast<const char*>(node->name) == name;
        };
        auto span = [](xmlNode* cell, const char* attr, int limit, bool zero_to_end) {
          xmlChar* raw = xmlGetProp(cell, reinterpret_cast<const xmlChar*>(attr));
          int n = 1;
          if (raw && !base::StringToInt(reinterpret_cast<const char*>(raw), &n)) n = 1;
          xmlFree(raw);
          return zero_to_end && !n ? limit : std::clamp(n, 1, limit);
        };
        std::vector<xmlNode*> rows;
        auto flush = [&]() -> bool {
          // Row spans stop at the end of a row group, including rowspan="0".
          std::map<int, std::pair<int, int>> active;  // Column -> (span, exclusive ending row).
          for (int r = 0; r < static_cast<int>(rows.size()); ++r) {
            Node* row = table->Add("tr");
            int column = 0;
            auto emit = [&](xmlNode* source_cell, int width, int height, bool continuation) {
              if (++model.imported_word_nodes > kMaxDocumentBlocks * 4) return false;
              auto* cell = row->Add("tc");
              if (width > 1 || height > 1 || continuation) {
                auto* props = cell->Add("tcPr");
                if (width > 1) props->Add("gridSpan")->SetAttr("w:val", base::NumberToString(width), cell->uri);
                if (height > 1 || continuation)
                  props->Add("vMerge")->SetAttr("w:val", continuation ? "continue" : "restart", cell->uri);
              }
              Node* local = nullptr;
              if (source_cell && !self(self, source_cell->children, cell, local, font)) return false;
              if (cell->children.empty() || !cell->children.back()->Is(W, "p")) cell->Add("p");
              column += width;
              return true;
            };
            auto pending = active.begin();
            auto continuation = [&]() {
              const int width = pending->second.first;
              ++pending;
              return emit(nullptr, width, 1, true);
            };
            std::vector<std::pair<int, std::pair<int,int>>> starts;
            for (auto* td = rows[r]->children; td; td = td->next) {
              if (!named(td, "td") && !named(td, "th")) continue;
              while (pending != active.end() && pending->first == column)
                if (!continuation()) return false;
              const int space = pending == active.end() ? 1000 : pending->first - column;
              const int width = span(td, "colspan", std::min(1000, space), false);
              const int height = span(td, "rowspan", static_cast<int>(rows.size()) - r, true);
              if (height > 1) starts.push_back({column, {width, r + height}});
              if (!emit(td, width, height, false)) return false;
            }
            while (pending != active.end()) {
              if (column < pending->first && !emit(nullptr, pending->first - column, 1, false)) return false;
              if (!continuation()) return false;
            }
            if (column > int(kMaxDocumentBlocks)) return false;
            columns = std::max(columns, column);
            std::erase_if(active, [&](const auto& entry) { return entry.second.second <= r + 1; });
            active.insert(starts.begin(), starts.end());
          }
          rows.clear();
          return true;
        };
        for (auto* item = source->children; item; item = item->next) {
          if (named(item, "tr")) rows.push_back(item);
          else if (named(item, "thead") || named(item, "tbody") || named(item, "tfoot")) {
            if (!flush()) return false;
            for (auto* tr = item->children; tr; tr = tr->next) if (named(tr, "tr")) rows.push_back(tr);
            if (!flush()) return false;
          }
        }
        if (!flush() || model.imported_word_nodes + columns > kMaxDocumentBlocks * 4) return false;
        model.imported_word_nodes += columns;
        for (int c = 0; c < columns; ++c) grid->Add("gridCol");
      } else if (tag == "tr" || tag == "td" || tag == "th") {
        paragraph = nullptr;
        Node* local = nullptr;
        auto* target = container->Add(tag == "table" ? "tbl" : tag == "tr" ? "tr" : "tc");
        if (!self(self, source->children, target, local, font)) return false;
        if (target->Is(W, "tc") && !target->First(W, "p")) target->Add("p");
      } else if (tag == "br") {
        if (!paragraph) paragraph = container->Add("p");
        paragraph->Add("r")->Add("br");
      } else {
        const bool heading = tag.size() == 2 && tag.front() == 'h' && tag.back() >= '1' && tag.back() <= '6';
        const bool block = heading || tag == "p" || tag == "div" || tag == "li" || tag == "section";
        if (block) paragraph = tag == "p" || heading ? container->Add("p") : nullptr;
        const Font next{font.bold || heading || tag == "b" || tag == "strong",
                        font.italic || tag == "i" || tag == "em", font.underline || tag == "u"};
        if (!self(self, source->children, container, paragraph, next)) return false;
        if (block) paragraph = nullptr;
      }
    }
    return true;
  };
  Node* paragraph = nullptr;
  if (!html_nodes(html_nodes, xmlDocGetRootElement(document.get()), body.get(), paragraph, {})) return {};
  return body;
}

// Index only uniquely paired everyone ranges in the main story. A range may
// cross paragraph boundaries; text boxes and other stories have independent IDs.
void ReadEveryoneRanges(Model& model, Node* body) {
  auto walk = [](auto&& self, Node* node, auto& visit) -> void {
    visit(node);
    for (const auto& child : node->children) {
      if (Namespace(child->uri) == W && !child->Is(W, "txbxContent") && !child->Is(W, "del"))
        self(self, child.get(), visit);
    }
  };
  struct Pair { Node* start = nullptr; Node* end = nullptr; bool invalid = false; };
  std::map<std::string, Pair> pairs;
  auto pair = [&](Node* node) {
    const bool start = node->Is(W, "permStart");
    if (!start && !node->Is(W, "permEnd")) return;
    const auto id = Val(node, "id");
    if (id.empty()) return;
    auto& range = pairs[id];
    if (start) {
      range.invalid |= range.start || range.end || Val(node, "edGrp") != "everyone" ||
          !Val(node, "ed").empty();
      range.start = node;
    } else {
      range.invalid |= !range.start || range.end;
      range.end = node;
    }
  };
  walk(walk, body, pair);
  struct Columns { Node* table; int64_t first, last; };
  struct Event { int delta; std::optional<Columns> columns; };
  std::map<Node*, Event> changes;
  auto enclosing_table = [](Node* node) {
    while (node && !node->Is(W, "tbl")) node = node->parent;
    return node;
  };
  for (const auto& [id, range] : pairs) {
    if (range.invalid || !range.end) continue;
    const auto first = Val(range.start, "colFirst"), last = Val(range.start, "colLast");
    std::optional<Columns> columns;
    if (!first.empty() || !last.empty()) {
      int lo, hi;
      if (!base::StringToInt(first, &lo) || !base::StringToInt(last, &hi) || lo < 0 || hi < lo) continue;
      Node* table = enclosing_table(range.start);
      if (table) {
        if (table != enclosing_table(range.end)) continue;
        columns = Columns{table, lo, hi};
      }
    }
    changes.emplace(range.start, Event{1, columns});
    changes.emplace(range.end, Event{-1, columns});
  }
  if (changes.empty()) return;
  int active = 0;
  std::map<Node*, std::multiset<std::pair<int64_t, int64_t>>> rectangles;
  std::vector<Columns> cells;
  auto collect = [&](auto&& self, Node* node, Node* table, int64_t& next_column) -> void {
    if (auto it = changes.find(node); it != changes.end()) {
      const auto& [delta, columns] = it->second;
      if (!columns) active += delta;
      else {
        auto& ranges = rectangles[columns->table];
        const auto bounds = std::pair(columns->first, columns->last);
        if (delta > 0) ranges.insert(bounds);
        else ranges.erase(ranges.find(bounds));
      }
    }
    if (node->Is(W, "tbl")) table = node;
    if (node->Is(W, "tr"))
      next_column = Units(Val(First(node->First(W, "trPr"), W, "gridBefore")), 1, 0, 0, 65535);
    const bool cell = node->Is(W, "tc");
    if (cell) {
      const int span = Units(Val(First(node->First(W, "tcPr"), W, "gridSpan")), 1, 1, 1, 65535);
      cells.push_back({table, next_column, next_column + span - 1});
      next_column += span;
    }
    const bool empty_paragraph = node->Is(W, "p") && std::ranges::all_of(node->children, [](const auto& child) {
      return child->Is(W, "pPr") || child->name.starts_with('#');
    });
    if (node->Is(W, "t") || empty_paragraph) {
      bool allowed = active > 0;
      for (const auto& member : cells) {
        auto ranges = rectangles.find(member.table);
        if (allowed) break;
        if (ranges == rectangles.end()) continue;
        allowed = std::ranges::any_of(ranges->second, [&](const auto& bounds) {
          return bounds.first <= member.first && bounds.second >= member.last;
        });
      }
      if (allowed) model.permission_text.insert(node);
    }
    int64_t nested_column = 0;
    for (const auto& child : node->children) {
      if (Namespace(child->uri) == W && !child->Is(W, "txbxContent") && !child->Is(W, "del"))
        self(self, child.get(), table, node->Is(W, "tbl") ? nested_column : next_column);
    }
    if (cell) cells.pop_back();
  };
  int64_t column = 0;
  collect(collect, body, nullptr, column);
}

bool Body(Model& model, Node* node, Styles& styles, int& next_row, int row, int col,
          bool editable, std::vector<WordField>& fields, std::optional<WordShading> cell_fill = std::nullopt,
          TableContext* table = nullptr, std::optional<size_t>* pending_mark = nullptr,
          const base::FunctionRef<bool()>* finish_section = nullptr) {
  std::optional<size_t> local_mark;
  auto& deleted_mark = pending_mark ? *pending_mark : local_mark;
  Node* continuing_table = nullptr;
  int layout_table_id = -1;
  bool header_prefix = true;
  for (size_t child_index = 0; child_index < node->children.size(); ++child_index) {
    const auto& child = node->children[child_index];
    if (IsAlternate(*child) || child->process_content) {
      if (auto* branch = child->process_content ? child.get() : SelectBranch(*child); branch && !Body(model, branch, styles, next_row, row, col, false, fields, cell_fill, table, &deleted_mark, finish_section))
        return false;
      continue;
    }
    if (Namespace(child->uri) != W) continue;
    auto tag = child->Local();
    if (tag == "moveFrom" || tag == "moveTo") model.doc->reliable_page_fields = false;
    if (tag == "tbl" || tag == "tr" || tag == "sectPr" || tag == "altChunk") deleted_mark.reset();
    if (tag == "altChunk") {
      if (auto imported = ReadWordChunk(model, *child, styles)) {
        auto* content = imported.get();
        model.imported_word_content.push_back(std::move(imported));
        std::vector<WordField> imported_fields;
        if (!Body(model, content, styles, next_row, row, col, false, imported_fields, cell_fill, table)) return false;
      }
      continue;
    }
    if (MoveBoundary(model, child.get())) continue;
    const Bookmark start = deleted_mark ? Bookmark{*deleted_mark, model.doc->blocks[*deleted_mark].runs.size()} :
                                          Bookmark{model.doc->blocks.size(), 0};
    if (tag == "bookmarkStart" || tag == "bookmarkEnd" || tag == "commentRangeStart" || tag == "commentRangeEnd") {
      ReadRangeBoundary(model, child.get(), start);
    } else if (tag == "p") {
      auto* props = child->First(W, "pPr");
      const auto style_id = Val(First(props, W, "pStyle"));
      auto [block, base] = table ? table->Paragraph(styles, style_id, First(props, W, "cnfStyle")) :
                                  styles.Paragraph(style_id);
      block.word_grid = model.doc->word_sections.at(model.word_section).GridFor(table != nullptr);
      block.body_paragraph = node->Is(W, "body");
      if (!table && model.word_section < model.doc->word_sections.size()) {
        const auto& section = model.doc->word_sections[model.word_section];
        block.rotate_cell_east_asian = section.rotated_east_asian || section.vertical_text;
      }
      block.ends_section = model.section_ends.contains(child.get());
      block.row = row;
      block.column = col;
      block.cell_fill = cell_fill;
      auto* mark_props = First(props, W, "rPr");
      if (First(mark_props, W, "moveFrom") || First(mark_props, W, "moveTo"))
        model.doc->reliable_page_fields = false;
      const bool section_locked = model.doc->filling_forms && model.doc->word_sections[model.word_section].protected_for_forms;
      block.editable = editable && !section_locked && model.move_ranges.empty() && fields.empty() && !First(props, W, "pPrChange") &&
          !First(mark_props, W, "moveFrom") && !First(mark_props, W, "moveTo") &&
          !First(mark_props, W, "ins") && !First(mark_props, W, "del") && !First(mark_props, W, "rPrChange");
      Binding binding{model.package->main, child.get(), {}};
      ParagraphProps(props, block, styles.theme);
      if (block.num_id > 0) {
        styles.List(*model.doc, block, base, !First(First(props, W, "numPr"), W, "ilvl"));
        ParagraphProps(props, block, styles.theme);
      }
      auto* mark = First(props, W, "rPr");
      styles.Apply(Val(First(mark, W, "rStyle")), block.mark, nullptr);
      RunProps(mark, false, block.mark, styles.theme);
      block.mark.properties = Run::Properties::kMark;
      block.mark.chinese_charset = styles.chinese_fonts.contains(block.mark.east_asian_family);
      InlineObjects objects;
      objects.start = start;
      auto* container = node->Is(W, "tc") ? node->parent.get() : node;
      auto* control = container && container->Is(W, "sdtContent") ? container->parent.get() : nullptr;
      if (!control || !control->Is(W, "sdt") || !fields.empty() ||
          !ReadContentControl(model, control, block, base, styles, child.get()))
        ReadInline(model, child.get(), styles, base, block, binding, fields, objects);
      if (!model.permission_text.empty()) {
        block.permission_range = true;
        block.permission_text_only = model.permission_text_only;
        bool allowed = block.runs.empty() && model.permission_text.contains(child.get());
        if (binding.leaves.size() == block.runs.size()) {
          for (size_t i = 0; i < block.runs.size(); ++i) {
            block.runs[i].permission_locked = !model.permission_text.contains(binding.leaves[i]);
            allowed |= !block.runs[i].permission_locked;
          }
        }
        block.editable &= allowed;
      }
      if (objects.has_body_field) {
        if (!fields.empty() || std::ranges::none_of(block.runs, &Run::field_content) ||
            std::ranges::none_of(block.runs, [](const Run& run) { return !run.field_content && !run.text.empty(); }))
          block.editable = false;
        if (block.editable)
          for (auto& run : block.runs)
            if (run.field_content) run.word_field_cache = std::make_shared<const std::u16string>(run.text);
      }
      if (!block.relax_east_asian_breaks && (styles.strict_japanese || !styles.prohibited.empty())) {
        for (auto& run : block.runs) {
          auto lang = base::ToLowerASCII(run.east_asian_language.empty() ? run.language : run.east_asian_language);
          if (lang.empty()) lang = base::ToLowerASCII(base.east_asian_language);
          if (styles.strict_japanese && (lang == "ja" || lang.starts_with("ja-"))) run.strict_japanese_breaks = true;
          else {
            auto rule = styles.prohibited.find(lang);
            if (rule == styles.prohibited.end()) rule = styles.prohibited.find(lang.substr(0, lang.find('-')));
            if (rule == styles.prohibited.end()) rule = styles.prohibited.find("");
            if (rule != styles.prohibited.end()) run.word_kinsoku = rule->second;
          }
        }
      }
      LocateRevision(model, First(props, W, "pPrChange"), WordRevision::kParagraphFormat, start, 0, block.runs.size());
      LocateRevision(model, First(First(props, W, "sectPr"), W, "sectPrChange"), WordRevision::kSectionFormat, start, block.runs.size(), block.runs.size());
      for (auto [name, kind] : {std::pair{"del", WordRevision::kDelete}, {"ins", WordRevision::kInsert},
                               {"rPrChange", WordRevision::kRunFormat}})
        LocateRevision(model, First(mark_props, W, name), kind, start, block.runs.size(), block.runs.size());
      std::map<Node*, size_t> artwork;
      for (auto* shape : objects.shapes) {
        if (auto polygon = shape->uri == kWps ? NativeShape(shape, styles.theme) : ReadPolygon(model, shape, model.doc->word_sections[model.word_section])) {
          if (shape->uri == kWps) {
            Node* anchor_node = shape;
            while (anchor_node && anchor_node->uri != kWp && anchor_node->uri != kStrictWp) anchor_node = anchor_node->parent;
            polygon->move_id = BindMovableDrawing(model, anchor_node);
          }
          artwork.emplace(shape, block.polygons.size());
          block.polygons.push_back(std::move(*polygon));
        }
      }
      if (First(mark_props, W, "moveFrom") && block.runs.empty() && row < 0 &&
          !block.ends_section && objects.shapes.empty() && !objects.has_drawing && objects.boxes.empty()) continue;
      if (block.runs.empty()) {
        block.runs.push_back(block.mark);
        block.word_run_bases.push_back({styles.CharacterBase(base, Val(First(mark_props, W, "rStyle"))), false});
        if (block.mark.hidden) block.editable = false;
      }
      if (objects.story_drawing) {
        block.replaceable_story_drawing = block.editable && !model.package->signed_package;
        block.editable = false;
      }
      if (!model.Add(std::move(block), std::move(binding))) return false;
      const size_t anchor = start.block;
      const bool joined_mark = deleted_mark.has_value();
      if (deleted_mark) JoinDeletedMark(model, anchor);
      deleted_mark.reset();
      if (First(mark_props, W, "del")) {
        model.doc->reliable_page_fields = false;
        if (!model.doc->blocks[anchor].ends_section) deleted_mark = anchor;
      }
      // Each text box is a separate Word story with its own field boundaries.
      for (Node* box : objects.boxes) {
        std::vector<WordField> box_fields;
        const size_t first = model.doc->blocks.size();
        const bool continuation = box->uri == kWps;
        Node* owner = continuation ? box : box->parent.get();
        Node* shape = owner->parent;
        unsigned id = 0, seq = 0;
        const auto story_id = owner->Attr("id");
        const bool linked = owner->uri == kWps &&
            ((!continuation && story_id.empty()) || (base::StringToUint(story_id, &id) && id <= 65535)) &&
            (!continuation || (base::StringToUint(owner->Attr("seq"), &seq) && seq && seq <= 65535));
        bool bottom = false;
        WordShapeAnchor placement;
        auto bounds = ShapeBounds(shape, model.doc->word_sections[model.word_section], bottom, placement);
        if (continuation) {
          if (!linked || bounds.IsEmpty()) continue;
          Block frame;
          frame.editable = false;
          frame.row = row;
          frame.column = col;
          if (!model.Add(std::move(frame), {})) return false;
        } else {
          auto outer_moves = std::exchange(model.move_ranges, {});
          if (!Body(model, box, styles, next_row, row, col, linked && editable && !section_locked &&
                    outer_moves.empty() && fields.empty(), box_fields)) return false;
          model.move_ranges = std::move(outer_moves);
        }
        if (!bounds.IsEmpty()) {
          // VML textbox insets are physical lengths in left, top, right, bottom order.
          auto* body_props = DrawingChild(shape, "bodyPr", kWps);
          const bool autofit = !placement.orientation && First(body_props, A, "spAutoFit") &&
              Attr(First(ShapeProperties(shape), A, "prstGeom"), "prst") == "rect";
          if (autofit && artwork.contains(shape) && !joined_mark && !First(mark_props, W, "del")) {
            auto& polygons = model.doc->blocks[anchor].polygons;
            if (artwork.at(shape) < polygons.size()) polygons[artwork.at(shape)].autofit_story = first;
          }
          if (body_props) {
            auto name = Attr(First(ShapeProperties(shape), A, "prstGeom"), "prst");
            if (name == "ellipse") bounds.Inset(gfx::Insets::VH(base::ClampRound(.146447 * bounds.height()), base::ClampRound(.146447 * bounds.width())));
            if (name == "triangle") bounds.Inset(gfx::Insets::TLBR(bounds.height() / 2, bounds.width() / 4, 0, bounds.width() / 4));
          }
          const auto inset = Attr(owner, "inset");
          auto values = base::SplitStringPiece(inset, ",", base::TRIM_WHITESPACE, base::SPLIT_WANT_ALL);
          auto side = [&](size_t i, double fallback) {
            constexpr auto names = std::to_array({"lIns", "tIns", "rIns", "bIns"});
            if (body_props) return Units(body_props->Attr(names[i]), 9525, base::ClampRound(fallback), 0, 32768);
            return base::ClampRound(i < values.size() ? ShapeUnit(values[i], fallback) : fallback);
          };
          bounds.Inset(gfx::Insets::TLBR(side(1, 4.8), side(0, 9.6), side(3, 4.8), side(2, 9.6)));
          for (size_t i = first; i < model.doc->blocks.size(); ++i) {
            auto& text = model.doc->blocks[i];
            text.bounds = bounds;
            text.floating_text = true;
            if (linked) text.linked_textbox.emplace(id, seq);
            text.autofit_text_box = autofit;
            if (body_props) {
              const auto horizontal = body_props->Attr("horzOverflow");
              text.shape_horizontal_overflow = horizontal != "clip";
              text.wrap_text_in_shape = body_props->Attr("wrap") != "none";
            }
            text.shape_overflow = ReadTextOverflow(body_props).value_or(TextOverflow::kOverflow);
            text.bottom_anchor = bottom;
            text.center_anchor = Attr(body_props, "anchor") == "ctr";
            text.shape_anchor = placement;
            text.shape = static_cast<int>(first);
            text.float_anchor = anchor;
          }
        }
      }
      if (model.section_ends.contains(child.get())) {
        if (finish_section && !(*finish_section)()) return false;
        ++model.word_section;
      }
    } else if (tag == "tbl") {
      const bool continued = child.get() == continuing_table;
      if (!continued) layout_table_id = next_row;
      const size_t formula_table = ++model.word_table_serial;
      const size_t first = model.doc->blocks.size();
      TableContext context(child.get(), styles);
      auto caption = Val(context.Property("tblCaption"));
      auto description = Val(context.Property("tblDescription"));
      if (!caption.empty() || !description.empty())
        model.doc->table_alternatives.emplace(formula_table, OfficeDocument::TableAlternative{
            base::UTF8ToUTF16(caption), base::UTF8ToUTF16(description)});
      context.header_prefix = !continued || header_prefix;
      continuing_table = nullptr;
      // Keep the two physical tables and their edit bindings. Only the
      // layout identity, header prefix and horizontal border run continue.
      if (!context.Property("tblpPr")) {
        for (size_t next = child_index + 1; next < node->children.size(); ++next) {
          auto* sibling = node->children[next].get();
          if (sibling->name.empty() || sibling->name.starts_with('#') || sibling->Is(W, "bookmarkStart") ||
              sibling->Is(W, "bookmarkEnd") || sibling->Is(W, "commentRangeStart") || sibling->Is(W, "commentRangeEnd")) continue;
          if (sibling->Is(W, "tbl") && !First(sibling->First(W, "tblPr"), W, "tblpPr") &&
              TableStyle(sibling, styles) == TableStyle(child.get(), styles)) continuing_table = sibling;
          break;
        }
      }
      context.pending = table ? table->pending.get() : &context.grids;
      if (table && row >= 0 && col >= 0) {
        if (!table->current_container) {
          auto cell = std::make_shared<WordTableCell>();
          cell->alignment = table->row_alignment;
          cell->parent = table->grid.container;
          cell->leading = table->cell_insets.left();
          cell->trailing = table->cell_insets.right();
          table->grid.children.push_back({col, table->cell_span, cell});
          table->current_container = std::move(cell);
        }
        context.grid.container = table->current_container;
      }
      const int column_width = model.doc->word_sections[model.word_section].ColumnBounds(0).width();
      if (!Body(model, child.get(), styles, next_row, row, col, editable, fields, cell_fill, &context, nullptr, finish_section)) return false;
      header_prefix = context.header_prefix;
      // Apply this grid only to its own rows; nested tables have their own grid.
      auto* grid = child->First(W, "tblGrid");
      std::vector<int> edges{0};
      if (grid) {
        for (auto* column : grid->All(W, "gridCol"))
          edges.push_back(base::saturated_cast<int>(int64_t{edges.back()} + TwipUnits(Val(column, "w"), 1, 0, 0, 65535)));
      }
      if (edges.size() > 1) {
        auto& widths = model.doc->word_table_grid_twips[formula_table];
        for (size_t i = 1; i < edges.size(); ++i) widths.push_back(edges[i] - edges[i - 1]);
      }
      auto* preferred = context.Property("tblW");
      auto* indent = context.Property("tblInd");
      auto* bidi = context.Property("bidiVisual");
      const bool rtl = bidi && On(Val(bidi));
      auto* position = context.Property("tblpPr");
      bool floating = position && !position->attrs.empty() && !table;
      for (Node* parent = child->parent; floating && parent; parent = parent->parent) {
        if (parent->Is(W, "txbxContent") || parent->Is(W, "footnote") || parent->Is(W, "endnote") || parent->Is(W, "comment"))
          floating = false;
      }
      if (floating) {
        auto placement = std::make_shared<WordTablePosition>();
        placement->allow_overlap = Val(context.Property("tblOverlap")) != "never";
        auto distance = [&](const char* key) { return TwipUnits(Val(position, key), 15, 0, -65536, 65536); };
        placement->horizontal = Val(position, "horzAnchor");
        placement->vertical = Val(position, "vertAnchor");
        placement->x_align = Val(position, "tblpXSpec");
        placement->y_align = Val(position, "tblpYSpec");
        auto coordinate = [&](const char* key) {
          return TwipUnits(Val(position, key), 1, 0, 0, 32767);
        };
        const int x = coordinate("tblpX"), y = coordinate("tblpY");
        // Word stores a zero offset as one twip to distinguish a floating table.
        placement->x = base::ClampRound(std::max(0, x - 1) / 15.);
        placement->y = base::ClampRound(std::max(0, y - 1) / 15.);
        placement->distance = gfx::Insets::TLBR(std::max(0, distance("topFromText")), std::max(0, distance("leftFromText")),
            std::max(0, distance("bottomFromText")), std::max(0, distance("rightFromText")));
        const bool ignored = !x && !y && placement->x_align.empty() && placement->y_align.empty() &&
            (placement->horizontal.empty() || placement->horizontal == "text") && placement->vertical != "text";
        if (!ignored)
          for (size_t j = first; j < model.doc->blocks.size(); ++j) model.doc->blocks[j].table_position = placement;
      }
      const int spacing = TwipUnits(Val(context.Property("tblCellSpacing"), "w"), 15, 0, 0, 32000);
      int first_row = INT_MAX, last_row = -1, columns = std::max(context.logical_columns, static_cast<int>(edges.size()) - 1);
      for (size_t i = first; i < model.doc->blocks.size(); ++i) {
        const auto& cell = model.doc->blocks[i];
        if (cell.table_depth_set || cell.column < 0) continue;
        first_row = std::min(first_row, cell.row);
        last_row = std::max(last_row, cell.row);
        columns = std::max(columns, cell.column + cell.grid_span);
      }
      auto& layout = context.grid;
      layout.columns = columns;
      layout.preferred = preferred;
      layout.rtl = rtl;
      if (Val(indent, "type") == "dxa") layout.indent = TwipUnits(Val(indent, "w"), 15, 0, -32768, 32768);
      if (Val(preferred, "type") == "dxa") layout.width = TwipUnits(Val(preferred, "w"), 15, 0, 0, 32768);
      if (Val(preferred, "type") == "pct") layout.percent = TablePercent(preferred);
      for (size_t i = first; i < model.doc->blocks.size(); ++i) {
        auto& b = model.doc->blocks[i];
        if (b.table_depth_set || b.column < 0) continue;
        b.table_depth_set = true;
        b.table_id = layout_table_id;
        b.formula_table = formula_table;
        b.rtl_table = rtl;
        b.table_columns = columns;
        b.fixed_table_layout = context.fixed;
        Node* exception = nullptr;
        if (auto it = context.row_exceptions.find(b.row); it != context.row_exceptions.end()) exception = it->second;
        b.cell_spacing = TwipUnits(Val(First(exception, W, "tblCellSpacing"), "w"), 15, spacing, 0, 32000);
        CellEdges perimeter;
        std::array<std::string_view, 4> sides{b.column ? "insideV" : "left",
            b.column + b.grid_span < columns ? "insideV" : "right", !continued && b.row == first_row ? "top" : "insideH",
            !continuing_table && std::max(b.row, b.merge_end_row) == last_row ? "bottom" : "insideH"};
        for (size_t side = 0; side < sides.size(); ++side) {
          auto* line = context.Property("tblBorders", sides[side]);
          if (sides[side] == "left" || sides[side] == "right") {
            if (auto* logical = context.Property("tblBorders", side ? "end" : "start")) line = logical;
          }
          auto* overrides = First(exception, W, "tblBorders");
          if (auto* edge = First(overrides, W, sides[side])) line = edge;
          if (sides[side] == "left" || sides[side] == "right") {
            if (auto* edge = First(overrides, W, side ? "end" : "start")) line = edge;
          }
          auto edge = ReadWordBorder(line, styles.theme);
          const bool outer = sides[side] != "insideV" && sides[side] != "insideH";
          if (b.cell_spacing && outer) perimeter[side] = edge;
          else if (!b.cell_edges[side].eighth_points) b.cell_edges[side] = edge;
        }
        if (b.cell_spacing) {
          if (rtl) std::swap(perimeter[0], perimeter[1]);
          b.perimeter_edges = std::make_shared<const CellEdges>(perimeter);
        }
        if (rtl) {
          std::swap(b.cell_edges[0], b.cell_edges[1]);
          b.cell_margins = gfx::Insets::TLBR(b.cell_margins.top(), b.cell_margins.right(),
                                             b.cell_margins.bottom(), b.cell_margins.left());
        }
        b.table_indent = layout.indent;
        b.table_width = layout.width;
        b.table_percent = layout.percent;
        b.table_container = layout.container;
        layout.blocks.push_back(i);
      }
      layout.requests = std::move(context.cell_widths);
      layout.edges = std::move(edges);
      context.pending->push_back(std::move(layout));
      if (!table) context.ResolveGrids(model.doc->blocks, column_width);
    } else if (tag == "tr") {
      auto* row_props = child->First(W, "trPr");
      LocateRevision(model, First(row_props, W, "del"), WordRevision::kDeleteRow, start, 0, 0);
      LocateRevision(model, First(row_props, W, "ins"), WordRevision::kInsertRow, start, 0, 0);
      if (First(row_props, W, "del")) continue;
      const int r = next_row++;
      if (auto* exception = child->First(W, "tblPrEx"); table && exception) table->row_exceptions.emplace(r, exception);
      int c = Units(Val(First(row_props, W, "gridBefore")), 1, 0, 0, 65535);
      auto* row_flags = First(row_props, W, "cnfStyle");
      if (table) {
        table->SelectStyles(child.get(), row_flags, nullptr, -1, 0);
        auto* jc = First(row_props, W, "jc");
        if (!jc) jc = First(child->First(W, "tblPrEx"), W, "jc");
        if (!jc) jc = table->RowProperty(nullptr, "jc");
        const auto value = Val(jc ? jc : table->Property("jc"));
        const bool rtl = table->Property("bidiVisual") && On(Val(table->Property("bidiVisual")));
        if (value == "center") table->row_alignment = WordTableAlignment::kCenter;
        else if (value == "end" || value == (rtl ? "left" : "right")) table->row_alignment = WordTableAlignment::kEnd;
        else table->row_alignment = WordTableAlignment::kStart;
        if (table->fixed) table->RequestWidth(0, c, table->RowProperty(row_props, "wBefore"));
      }
      auto* width_after = table ? table->RowProperty(row_props, "wAfter") : nullptr;
      auto* height = table ? table->RowProperty(row_props, "trHeight") : First(row_props, W, "trHeight");
      const auto rule = Val(height, "hRule");
      const int minimum = rule.empty() || rule == "atLeast" ? Units(Val(height), 15, 0, 0, 32768) : 0;
      const int twips = rule == "exact" ? Units(Val(height), 1, 0, 0, 31680) : 0;
      const int exact = twips ? std::max(1, (twips + 7) / 15) : 0;
      auto* header = table ? table->RowProperty(row_props, "tblHeader") : First(row_props, W, "tblHeader");
      if (table) table->header_prefix &= header && On(Val(header));
      auto* keep = table ? table->RowProperty(row_props, "cantSplit") : First(row_props, W, "cantSplit");

      std::map<std::pair<int, int>, size_t> next_merges;
      auto cells = WordRowCells(child.get());
      std::erase_if(cells, [&](Node* cell) {
        auto* props = cell->First(W, "tcPr");
        auto* deleted = First(props, W, "cellDel");
        if (deleted) LocateRevision(model, deleted, WordRevision::kDeleteCell, start, 0, 0);
        return deleted != nullptr;
      });
      for (size_t begin = 0, end; begin < cells.size(); begin = end) {
        auto* props = cells[begin]->First(W, "tcPr");
        const Bookmark position{model.doc->blocks.size(), 0};
        LocateRevision(model, First(props, W, "cellIns"), WordRevision::kInsertCell, position, 0, 0);
        LocateRevision(model, First(props, W, "cellMerge"), WordRevision::kCellMerge, position, 0, 0);
        end = begin + 1;
        if (Val(First(props, W, "hMerge")) == "restart") {
          while (end < cells.size()) {
            auto* merge = First(cells[end]->First(W, "tcPr"), W, "hMerge");
            if (!merge || (!Val(merge).empty() && Val(merge) != "continue")) break;
            ++end;
          }
        }
        auto* row_layout = First(child->First(W, "tblPrEx"), W, "tblLayout");
        const bool fixed_row = row_layout ? Val(row_layout, "type") == "fixed" : table && table->fixed;
        int span = 0, preferred_width = 0, preferred_percent = 0;
        for (size_t n = begin; n < end; ++n) {
          auto* member = cells[n]->First(W, "tcPr");
          const int columns = Units(Val(First(member, W, "gridSpan")), 1, 1, 1, 65535);
          if (table) table->SelectStyles(child.get(), row_flags, First(member, W, "cnfStyle"), c + span, columns);
          auto* width = First(member, W, "tcW");
          if (!width && table) width = table->CellProperty("tcW");
          if (table) table->RequestWidth(c + span, columns, width);
          if (!fixed_row && width) {
            const auto type = Val(width, "type");
            if (type == "pct") preferred_percent = std::min(5000, preferred_percent + TablePercent(width));
            else if (type.empty() || type == "dxa")
              preferred_width = std::min(32768, preferred_width + TwipUnits(Val(width, "w"), 15, 0, 0, 32768));
          }
          span = std::min(1000000, span + columns);
        }
        if (table && end != begin + 1)
          table->SelectStyles(child.get(), row_flags, First(props, W, "cnfStyle"), c, span);
        auto cell_property = [&](std::string_view name) {
          auto* direct = First(props, W, name);
          return direct || !table ? direct : table->CellProperty(name);
        };
        const auto direction = Val(cell_property("textDirection"));
        auto* hide = cell_property("hideMark");
        auto* nowrap = cell_property("noWrap");
        auto* preferred_cell = cell_property("tcW");
        std::optional<int> nowrap_width;
        if (!fixed_row && nowrap && On(Val(nowrap))) {
          const auto type = Val(preferred_cell, "type");
          if (!preferred_cell || type == "auto" || type == "pct") nowrap_width = 0;
          else if (preferred_width) nowrap_width = preferred_width;
        }
        auto* last_props = cells[end - 1]->First(W, "tcPr");
        auto* row_shading = table ? table->CellProperty("shd") : nullptr;
        auto* row_align = table ? table->CellProperty("vAlign") : nullptr;
        auto margin = [&](std::string_view side, std::string_view legacy = {}) {
          auto* edge = TableChild(First(side == "end" ? last_props : props, W, "tcMar"), side, legacy);
          if (!edge && table) edge = table->CellProperty("tcMar", side, legacy);
          if (!edge) edge = TableChild(First(child->First(W, "tblPrEx"), W, "tblCellMar"), side, legacy);
          if (!edge && table) edge = table->Property("tblCellMar", side, legacy);
          const auto type = Val(edge, "type");
          return type.empty() || type == "dxa" ? Units(Val(edge, "w"), 15, 0, 0, 32768) : 0;
        };
        const auto insets = gfx::Insets::TLBR(margin("top"), margin("start", "left"), margin("bottom"), margin("end", "right"));
        if (table) {
          table->current_container.reset();
          table->cell_span = span;
          table->cell_insets = insets;
        }
        auto* shading = First(props, W, "shd");
        if (!shading) shading = row_shading;
        auto fill = shading ? ReadShading(shading, styles.theme) : cell_fill;
        CellEdges borders;
        constexpr std::array sides{"left", "right", "top", "bottom"};
        for (size_t side = 0; side < sides.size(); ++side) {
          auto* direct = First(side == 1 ? last_props : props, W, "tcBorders");
          auto* line = First(direct, W, sides[side]);
          if (side < 2) {
            if (auto* logical = First(direct, W, side ? "end" : "start")) line = logical;
          }
          if (Val(line) == "none") line = nullptr;
          if (!line && table && side < 2) line = table->CellProperty("tcBorders", side ? "end" : "start");
          if (!line && table) line = table->CellProperty("tcBorders", sides[side]);
          if (Val(line) != "none") borders[side] = ReadWordBorder(line, styles.theme);
        }
        auto* merge = First(props, W, "vMerge");
        auto* revision = First(props, W, "cellMerge");
        const auto merge_state = revision ? Val(revision, "vMerge") : Val(merge);
        const bool merge_start = revision ? merge_state == "rest" : merge && merge_state == "restart";
        const bool merge_continue = revision ? merge_state == "cont" : merge && (merge_state.empty() || merge_state == "continue");
        auto* align = First(props, W, "vAlign");
        auto vertical = Val(align ? align : row_align);
        size_t first = model.doc->blocks.size();
        for (size_t n = begin; n < end; ++n) {
          // Ignore the required empty paragraph of a covered cell. Contentful
          // paragraphs retain their original XML bindings in the merged cell.
          if (n != begin && std::ranges::all_of(cells[n]->children, [](const auto& item) {
                return item->name.empty() || item->Is(W, "tcPr") || (item->Is(W, "p") &&
                    std::ranges::all_of(item->children, [](const auto& child) {
                      return child->name.empty() || child->Is(W, "pPr");
                    }));
              })) continue;
          if (!Body(model, cells[n], styles, next_row, r, c, editable && cells[n]->parent == child.get() && !First(row_props, W, "ins"),
                    fields, fill, table, nullptr, finish_section)) return false;
        }
        std::optional<size_t> anchor;
        const auto key = std::pair(c, span);
        if (table && (merge_start || merge_continue) && first < model.doc->blocks.size() && model.doc->blocks[first].row == r) {
          auto previous = table->merges.find(key);
          if (merge_start) next_merges.emplace(key, first);
          else if (merge_continue && previous != table->merges.end()) {
            anchor = model.doc->blocks[previous->second].source_index;
            auto& origin = model.doc->blocks[previous->second];
            origin.merge_end_row = r;
            if (borders[3].eighth_points) origin.cell_edges[3] = borders[3];
            origin.merge_ends_exact = exact > 0;
            next_merges.emplace(key, previous->second);
          }
        }
        auto* fit = First(props, W, "tcFitText");
        bool fit_first = fit && On(Val(fit));
        for (size_t i = first; i < model.doc->blocks.size(); ++i) {
          auto& b = model.doc->blocks[i];
          if (b.row != r) continue;
          b.formula_row = table ? table->row_index + 1 : 0;
          b.table_alignment = table ? table->row_alignment : WordTableAlignment::kStart;
          b.cell_fit_text = !b.floating_text && std::exchange(fit_first, false);
          b.grid_span = span;
          b.row_min_height = minimum;
          b.row_exact_height = exact;
          b.cell_margins = insets;
          if (direction == "tbRl" || direction == "rl") b.cell_direction = Block::CellDirection::kDown;
          if (direction == "btLr" || direction == "lr") b.cell_direction = Block::CellDirection::kUp;
          if (direction == "tbLrV" || direction == "tbRlV" || direction == "lrV" || direction == "rlV")
            b.cell_direction = Block::CellDirection::kDownLeftToRight;
          b.rotate_cell_east_asian = !b.floating_text && (direction == "lrTbV" || direction == "tbV");
          b.nowrap_width = nowrap_width;
          b.cell_preferred_width = preferred_width;
          b.cell_preferred_percent = preferred_percent;
          b.hide_cell_mark = hide && On(Val(hide));
          b.cell_edges = borders;
          b.repeat_header = table && table->header_prefix;
          b.keep_row = keep && On(Val(keep));
          b.merge_anchor = anchor;
          if (anchor) b.editable = false;
          if (vertical == "center") b.cell_alignment = Block::CellAlignment::kCenter;
          if (vertical == "bottom") b.cell_alignment = Block::CellAlignment::kBottom;
        }
        c = std::min(1000000, c + span);
      }
      if (table) {
        const int after = Units(Val(First(row_props, W, "gridAfter")), 1, 0, 0, 65535);
        if (table->fixed) table->RequestWidth(c, after, width_after);
        ++table->row_index;
        table->merges = std::move(next_merges);
        table->logical_columns = std::max(table->logical_columns, c + after);
      }
    } else if (tag == "sdt" || tag == "sdtContent" || tag == "customXml" || tag == "ins" || tag == "moveTo") {
      const auto first_block = model.doc->blocks.size();
      const bool rich = tag == "sdt" && ReadBoundRichText(model, child.get());
      if (!Body(model, child.get(), styles, next_row, row, col, editable && (tag != "sdt" || rich) &&
                tag != "ins" && tag != "moveTo", fields, cell_fill, table, &deleted_mark, finish_section))
        return false;
      if (tag == "sdt" && model.doc->blocks.size() > first_block) {
        auto& last = model.doc->blocks.back();
        ReadControlEnd(child.get(), last, last.mark, styles);
      }
    }
  }
  return true;
}

void CollectSections(Node* container, std::vector<Node*>& properties, std::set<Node*>& ends) {
  for (const auto& child : container->children) {
    if (child->Is(W, "p")) {
      if (auto* section = First(child->First(W, "pPr"), W, "sectPr")) {
        properties.push_back(section);
        ends.insert(child.get());
      }
    } else if (IsAlternate(*child) || child->process_content) {
      if (auto* branch = child->process_content ? child.get() : SelectBranch(*child)) CollectSections(branch, properties, ends);
    } else if (child->Is(W, "sdt") || child->Is(W, "sdtContent") ||
               child->Is(W, "customXml") || child->Is(W, "ins") || child->Is(W, "moveTo")) {
      CollectSections(child.get(), properties, ends);
    }
  }
}

void SetWordAttribute(Node* node, std::string_view name, std::string value) {
  std::string prefix = node->name.substr(0, node->name.find(':') + 1);
  if (prefix.empty()) {
    prefix = "crofficeWord:";
    node->SetAttr("xmlns:crofficeWord", node->uri, "http://www.w3.org/2000/xmlns/");
  }
  node->SetAttr(prefix + std::string(name), std::move(value), node->uri);
}

Node* Property(Node* props, std::string_view tag, std::string_view successors);
void WriteControlText(Node* leaf, std::string_view text, bool multiline);

void WriteContentCheckbox(Node* data, Node* glyph, bool state, char16_t symbol, const std::string& font) {
  auto* checked = Word14Child(data, "checked");
  if (!checked) checked = data->Add("checked", data->children.empty() ? nullptr : data->children.front().get());
  SetWordAttribute(checked, "val", state ? "1" : "0");
  if (glyph->Is(W, "sym")) {
    SetWordAttribute(glyph, "font", font);
    SetWordAttribute(glyph, "char", base::StringPrintf("%04X", static_cast<unsigned>(symbol)));
  } else glyph->SetText(base::UTF16ToUTF8(std::u16string(1, symbol)));
  auto* run = glyph->parent.get();
  auto* props = run->First(W, "rPr");
  if (!props) props = run->Add("rPr", glyph);
  auto* fonts = props->First(W, "rFonts");
  if (!fonts) {
    Node* before = nullptr;
    for (const auto& child : props->children)
      if (!child->name.empty() && !child->Is(W, "rStyle")) { before = child.get(); break; }
    fonts = props->Add("rFonts", before);
  }
  std::erase_if(fonts->attrs, [&](const Attribute& a) {
    return Namespace(a.uri) == W && base::EndsWith(a.name, "theme", base::CompareCase::INSENSITIVE_ASCII);
  });
  for (const char* attr : {"ascii", "hAnsi", "eastAsia", "cs"}) SetWordAttribute(fonts, attr, font);
}

// Reset the value of a simple unbound control while retaining the item layout.
size_t ResetRepeatedValue(Model& model, Node* control) {
  if (!control->Is(W, "sdt")) return 0;
  auto* pr = control->First(W, "sdtPr");
  auto* content = control->First(W, "sdtContent");
  if (!content || !pr || FormMapping(pr) || Word15Child(pr, "repeatingSectionItem") ||
      Word15Child(pr, "repeatingSection")) return 0;
  auto* date = First(pr, W, "date");
  auto* list = First(pr, W, "comboBox");
  if (!list) list = First(pr, W, "dropDownList");
  auto* box = Word14Child(pr, "checkbox");
  if (!box && !date && !list && !First(pr, W, "text") && !First(pr, W, "richText")) {
    // With no type element, an SDT defaults to rich text.
    constexpr std::string_view common = " alias tag id lock placeholder showingPlcHdr rPr temporary ";
    for (const auto& child : pr->children)
      if (!child->name.empty() && (!child->Is(W, child->Local()) ||
          !common.contains(" " + std::string(child->Local()) + " "))) return 0;
  }
  if (auto* showing = First(pr, W, "showingPlcHdr"); showing && On(Val(showing))) return 0;
  Node* container = content;
  if (auto* cell = container->First(W, "tc")) {
    for (const auto& child : container->children) if (!child->name.empty() && child.get() != cell) return 0;
    container = cell;
  }
  auto paragraphs = container->All(W, "p");
  if (!paragraphs.empty()) {
    for (const auto& child : container->children)
      if (!child->name.empty() && !child->Is(W, "tcPr") && !child->Is(W, "p")) return 0;
  } else paragraphs.push_back(container);
  std::vector<Node*> leaves;
  for (auto* paragraph : paragraphs) {
    for (const auto& child : paragraph->children) {
      if (child->name.empty() || child->Is(W, "pPr")) continue;
      if (!child->Is(W, "r")) return 0;
      for (const auto& leaf : child->children) {
        if (leaf->name.empty() || leaf->Is(W, "rPr")) continue;
        if (!leaf->Is(W, "t") && !leaf->Is(W, "br") && !leaf->Is(W, "cr") &&
            !leaf->Is(W, "tab") && !(box && leaf->Is(W, "sym"))) return 0;
        if (paragraph == paragraphs.front()) leaves.push_back(leaf.get());
      }
    }
  }
  if (box) {
    if (leaves.size() != 1 || (!leaves[0]->Is(W, "t") && !leaves[0]->Is(W, "sym"))) return 0;
    auto* checked = Word14Child(box, "checked");
    const bool was_checked = checked && On(ExtensionAttribute(checked, kWord14, "val"));
    auto* state = Word14Child(box, "uncheckedState");
    auto hex = ExtensionAttribute(state, kWord14, "val");
    auto font = ExtensionAttribute(state, kWord14, "font");
    unsigned symbol = 0x2610;
    if (!hex.empty() && (hex.size() != 4 || !base::HexStringToUInt(hex, &symbol) ||
        symbol < 32 || (symbol >= 0xd800 && symbol <= 0xdfff) || symbol >= 0xfffe)) return 0;
    auto* glyph = leaves.front();
    if (!was_checked) {
      unsigned displayed = 0;
      if (glyph->Is(W, "sym") ? base::HexStringToUInt(Val(glyph, "char"), &displayed) && displayed == symbol :
          glyph->Value() == base::UTF16ToUTF8(std::u16string(1, static_cast<char16_t>(symbol)))) return 0;
    }
    WriteContentCheckbox(box, glyph, false, static_cast<char16_t>(symbol), font.empty() ? "MS Gothic" : font);
    return 1;
  }
  const auto text = base::UTF16ToUTF8(FormPlaceholder(model, pr));
  for (size_t n = 1; n < paragraphs.size(); ++n) container->Take(paragraphs[n]);
  if (leaves.empty()) leaves.push_back(paragraphs.front()->Add("r")->Add("t"));
  for (auto* leaf : leaves) WriteControlText(leaf, leaf == leaves.front() ? text : "", true);
  SetWordAttribute(Property(pr, "showingPlcHdr", " dataBinding temporary id tag comboBox date dropDownList richText text "), "val", "1");
  if (auto* type = date ? date : list) std::erase_if(type->attrs, [&](const Attribute& attr) {
    return Namespace(attr.uri) == W && std::string_view(attr.name).substr(attr.name.rfind(':') + 1) ==
        (date ? "fullDate" : "lastValue");
  });
  return text.size();
}

size_t ResetRepeatedChildren(Model& model, Node* node, size_t budget) {
  size_t changed = 0;
  if (node->Is(W, "sdt")) {
    auto* props = node->First(W, "sdtPr");
    if (Word15Child(props, "repeatingSection") || FormMapping(props)) return 0;
    changed += ResetRepeatedValue(model, node);
  }
  for (const auto& child : node->children) {
    if (changed >= budget) break;
    if (!child->name.empty()) changed += ResetRepeatedChildren(model, child.get(), budget - changed);
  }
  return changed;
}

bool IsPictureDrawingId(const Node& node) {
  return ((node.uri == kWp || node.uri == kStrictWp) && node.Local() == "docPr") ||
      ((node.uri == "http://schemas.openxmlformats.org/drawingml/2006/picture" ||
        node.uri == "http://purl.oclc.org/ooxml/drawingml/picture") && node.Local() == "cNvPr");
}

bool RepeatablePicture(Model& model, Node* drawing) {
  auto* shape = DrawingChild(drawing, "inline", kWp, kStrictWp);
  if (!shape || !DrawingChild(shape, "docPr", shape->uri)) return false;
  auto* data = First(First(shape, A, "graphic"), A, "graphicData");
  auto* pic = DrawingChild(data, "pic", "http://schemas.openxmlformats.org/drawingml/2006/picture",
                           "http://purl.oclc.org/ooxml/drawingml/picture");
  auto* blip = pic ? First(DrawingChild(pic, "blipFill", pic->uri), A, "blip") : nullptr;
  return blip && (!EmbeddedImage(*model.package, model.links, blip, false).empty() ||
                  !EmbeddedSvg(*model.package, model.links, blip).empty());
}

// Rebuild the cached Word items before collecting paragraph, table and form bindings.
// Each relative mapping retains its original namespace prefixes and suffix.
void RestoreRepeatingSections(Model& model, Node* body) {
  if (std::ranges::none_of(model.links, [](const auto& entry) { return entry.second.Is("customXml"); })) return;
  auto walk = [](auto& self, Node* node, auto&& visit, bool all_branches = false) -> void {
    visit(node);
    if (!all_branches && IsAlternate(*node)) {
      if (auto* branch = SelectBranch(*node)) self(self, branch, visit);
      return;
    }
    for (const auto& child : node->children)
      if (!child->name.empty()) self(self, child.get(), visit, all_branches);
  };
  std::set<int> ids;
  std::set<unsigned> drawing_ids;
  unsigned next_drawing = 1;
  bool scanned_other_stories = false;
  auto reserve_drawing_id = [&](Node* node) {
    if (IsPictureDrawingId(*node)) {
      unsigned id;
      if (base::StringToUint(node->Attr("id"), &id)) drawing_ids.insert(id);
    }
  };
  bool has_sections = false;
  walk(walk, body, [&](Node* node) {
    reserve_drawing_id(node);
    if (!node->Is(W, "sdtPr")) return;
    int id;
    if (base::StringToInt(Val(node->First(W, "id")), &id)) ids.insert(id);
    has_sections |= Word15Child(node, "repeatingSection") != nullptr;
  }, true);
  if (!has_sections) return;
  size_t remaining = kMaxDocumentBlocks, remaining_bytes = 32u << 20;
  int next_id = 1;
  std::map<Node*, size_t> positions;
  auto position = [&](Node* element) {
    Node* parent = element->parent.get();
    if (!parent || parent->name.empty()) return size_t{1};
    if (!positions.contains(element)) {
      std::map<std::pair<std::string_view, std::string_view>, size_t> counts;
      for (const auto& child : parent->children) if (!child->name.empty())
        positions[child.get()] = ++counts[{child->uri, child->Local()}];
    }
    return positions.at(element);
  };
  walk(walk, body, [&](Node* control) {
    if (!control->Is(W, "sdt")) return;
    auto* pr = control->First(W, "sdtPr");
    if (!Word15Child(pr, "repeatingSection")) return;
    auto* content = control->First(W, "sdtContent");
    if (!content) return;
    std::vector<Node*> items;
    for (const auto& child : content->children) {
      if (child->name.empty()) continue;
      if (!child->Is(W, "sdt") || !Word15Child(child->First(W, "sdtPr"), "repeatingSectionItem")) return;
      items.push_back(child.get());
    }
    if (items.empty()) return;
    std::vector<Node*> records;
    ResolveFormMapping(model, FormMapping(pr), &records);
    if (records.empty() || records.size() > kMaxDocumentBlocks) return;
    const size_t cached_items = std::min(records.size(), items.size());
    for (size_t i = 0; i < cached_items && remaining_bytes; ++i) {
      const size_t changed = ResetRepeatedChildren(model, items[i], remaining_bytes);
      if (changed) model.modified.insert(model.package->main);
      remaining_bytes -= std::min(changed, remaining_bytes);
    }
    if (records.size() > items.size()) {
      size_t nodes = 0, bytes = 0;
      bool shared_identity = false;
      walk(walk, items.front(), [&](Node* node) {
        nodes += 1 + node->children.size();
        bytes += node->name.size() + node->uri.size();
        for (const auto& attr : node->attrs) bytes += attr.name.size() + attr.value.size() + attr.uri.size();
        for (const auto& child : node->children) if (child->name.empty()) bytes += child->text.size();
        // Review ranges and drawings may also have IDs referenced outside the item.
        if ((node->Is(W, "drawing") && !RepeatablePicture(model, node)) || node->Is(W, "pict") || node->Is(W, "bookmarkStart") || node->Is(W, "bookmarkEnd") ||
            node->Is(W, "commentReference") || node->Is(W, "commentRangeStart") || node->Is(W, "commentRangeEnd") ||
            node->Is(W, "ins") || node->Is(W, "del") || node->Is(W, "moveFrom") || node->Is(W, "moveTo")) shared_identity = true;
      }, true);
      const size_t extra = records.size() - items.size();
      if (shared_identity || extra > remaining / nodes || extra > remaining_bytes / std::max<size_t>(1, bytes)) return;
      if (!scanned_other_stories && !drawing_ids.empty()) {
        for (const auto& [id, link] : model.links) {
          if (link.Is("header") || link.Is("footer") || link.Is("footnotes") || link.Is("endnotes") || link.Is("comments"))
            if (auto* story = model.package->Part(link.target)) walk(walk, story, reserve_drawing_id, true);
        }
        scanned_other_stories = true;
      }
      remaining -= extra * nodes;
      remaining_bytes -= extra * bytes;
      while (items.size() < records.size()) {
        auto copy = items.front()->Clone();
        walk(walk, copy.get(), [&](Node* node) {
          if (IsPictureDrawingId(*node)) {
            while (drawing_ids.contains(next_drawing)) ++next_drawing;
            node->SetAttr("id", base::NumberToString(next_drawing++));
          }
          if ((node->uri == kWp || node->uri == kStrictWp) && node->Local() == "inline")
            std::erase_if(node->attrs, [](const Attribute& attr) {
              return attr.uri == "http://schemas.microsoft.com/office/word/2010/wordprocessingDrawing" &&
                  (attr.name.ends_with(":anchorId") || attr.name.ends_with(":editId"));
            });
          if (node->Is(W, "sdtPr")) if (auto* id = node->First(W, "id")) {
            while (ids.contains(next_id)) ++next_id;
            SetWordAttribute(id, "val", base::NumberToString(next_id++));
          }
          if (node->Is(W, "p")) std::erase_if(node->attrs, [](const Attribute& attr) {
            auto name = std::string_view(attr.name);
            const auto local = name.substr(name.rfind(':') + 1);
            return attr.uri == kWord14 && (local == "paraId" || local == "textId");
          });
        }, true);
        items.push_back(content->Insert(std::move(copy)));
      }
      model.modified.insert(model.package->main);
    }
    if (items.size() > records.size()) {
      std::set<Node*> surplus(items.begin() + records.size(), items.end());
      std::erase_if(content->children, [&](const auto& child) { return surplus.contains(child.get()); });
      items.resize(records.size());
      model.modified.insert(model.package->main);
    }
    model.bound_repeating_sections.insert(control);
    const std::set<Node*> members(records.begin(), records.end());
    std::map<std::tuple<std::string, std::string, std::string>, RepeatPath> paths;
    for (size_t i = 0; i < items.size(); ++i) {
      std::vector<size_t> indices;
      for (Node* xml = records[i]; xml && !xml->name.empty(); xml = xml->parent.get())
        indices.push_back(position(xml));
      walk(walk, items[i], [&](Node* node) {
        if (!node->Is(W, "sdtPr")) return;
        auto* binding = FormMapping(node);
        if (!binding) return;
        const auto original = MappingAttribute(binding, "xpath");
        auto [entry, fresh] = paths.try_emplace({MappingAttribute(binding, "storeItemID"), MappingAttribute(binding, "prefixMappings"), original},
                                                RepeatPath{members, {}, {}});
        auto& plan = entry->second;
        if (fresh) ResolveFormMapping(model, binding, nullptr, &plan);
        if (!plan.relative || plan.steps.size() != indices.size()) return;
        std::string xpath;
        for (size_t n = 0; n < indices.size(); ++n)
          xpath += "/" + plan.steps[n] + "[" + base::NumberToString(indices[indices.size() - 1 - n]) + "]";
        xpath += plan.suffix;
        if (xpath == original) return;
        for (auto& attr : binding->attrs) {
          if ((Namespace(attr.uri) == W || attr.uri == binding->uri) &&
              std::string_view(attr.name).substr(attr.name.rfind(':') + 1) == "xpath") {
            attr.value = std::move(xpath);
            model.modified.insert(model.package->main);
            break;
          }
        }
      });
    }
  });
}

void SetWordValue(Node* node, std::string value) {
  SetWordAttribute(node, "val", std::move(value));
}

// Insert a direct property before its schema successors, retaining extensions
// and unrelated properties from the source XML.
Node* Property(Node* props, std::string_view tag, std::string_view successors) {
  if (Node* existing = props->First(W, tag)) return existing;
  for (const auto& child : props->children) {
    if (!child->name.empty() && successors.find(" " + std::string(child->Local()) + " ") != successors.npos)
      return props->Add(tag, child.get());
  }
  return props->Add(tag);
}

bool FontChanged(const Run& a, const Run& b) {
  return a.family != b.family || a.high_ansi_family != b.high_ansi_family ||
         a.east_asian_family != b.east_asian_family || a.complex_family != b.complex_family;
}

void WriteTypeface(Node* props, const Run& run) {
  Node* fonts = props->First(W, "rFonts");
  if (!fonts) {
    Node* style = props->First(W, "rStyle");
    fonts = props->Add("rFonts", style ? style->Next() :
                       (props->children.empty() ? nullptr : props->children.front().get()));
  }
  std::erase_if(fonts->attrs, [&](const Attribute& attr) {
    const auto name = std::string_view(attr.name).substr(attr.name.find(':') + 1);
    return attr.uri == fonts->uri && (name == "asciiTheme" || name == "hAnsiTheme" ||
        name == "eastAsiaTheme" || name == "cstheme" || name == "csTheme");
  });
  SetWordAttribute(fonts, "ascii", run.family);
  SetWordAttribute(fonts, "hAnsi", run.high_ansi_family);
  SetWordAttribute(fonts, "eastAsia", run.east_asian_family);
  SetWordAttribute(fonts, "cs", run.complex_family);
}

void RemoveAttributes(Node* node, std::initializer_list<std::string_view> names) {
  std::erase_if(node->attrs, [&](const auto& attr) {
    const auto local = std::string_view(attr.name).substr(attr.name.find(':') + 1);
    return attr.uri == node->uri && std::ranges::contains(names, local);
  });
}

PageGeometry ReadPageGeometry(Node* section) {
  auto* size = First(section, W, "pgSz");
  auto* margin = First(section, W, "pgMar");
  PageGeometry original;
  original.width = TwipUnits(Val(size, "w"), 1, original.width, 1, 1000000);
  original.height = TwipUnits(Val(size, "h"), 1, original.height, 1, 1000000);
  original.landscape = Val(size, "orient") == "landscape";
  original.left = TwipUnits(Val(margin, "left"), 1, original.left, 0, 1000000);
  original.right = TwipUnits(Val(margin, "right"), 1, original.right, 0, 1000000);
  original.top = TwipUnits(Val(margin, "top"), 1, original.top, -1000000, 1000000);
  original.bottom = TwipUnits(Val(margin, "bottom"), 1, original.bottom, -1000000, 1000000);
  original.header = TwipUnits(Val(margin, "header"), 1, original.header, 0, 1000000);
  original.footer = TwipUnits(Val(margin, "footer"), 1, original.footer, 0, 1000000);
  return original;
}

void TrackSectionFormatting(Model& model, Node* section) {
  if (model.doc->track_revisions && model.doc->track_formatting && !section->First(W, "sectPrChange")) {
    auto previous = section->Clone();
    std::erase_if(previous->children, [](const auto& child) {
      return child->Is(W, "headerReference") || child->Is(W, "footerReference");
    });
    auto* revision = section->Add("sectPrChange");
    model.StampRevision(revision);
    revision->Insert(std::move(previous));
  }
}

void WritePageGeometry(Model& model, Node* section, const PageGeometry& original, const PageGeometry& next) {
  auto* margin = section->First(W, "pgMar");
  TrackSectionFormatting(model, section);
  auto* previous = First(section->First(W, "sectPrChange"), W, "sectPr");
  if (previous && !previous->First(W, "pgSz") &&
      (original.width != next.width || original.height != next.height || original.landscape != next.landscape)) {
    auto* old = Property(previous, "pgSz", " pgMar paperSrc pgBorders lnNumType pgNumType cols formProt vAlign noEndnote titlePg textDirection bidi rtlGutter docGrid printerSettings ");
    SetWordAttribute(old, "w", base::NumberToString(original.width));
    SetWordAttribute(old, "h", base::NumberToString(original.height));
    SetWordAttribute(old, "orient", original.landscape ? "landscape" : "portrait");
  }
  if (previous && !previous->First(W, "pgMar") && (original.left != next.left || original.right != next.right ||
      original.top != next.top || original.bottom != next.bottom || original.header != next.header || original.footer != next.footer)) {
    auto* old = Property(previous, "pgMar", " paperSrc pgBorders lnNumType pgNumType cols formProt vAlign noEndnote titlePg textDirection bidi rtlGutter docGrid printerSettings ");
    for (auto [key, value] : {std::pair{"top", original.top}, {"bottom", original.bottom}, {"left", original.left},
         {"right", original.right}, {"header", original.header}, {"footer", original.footer}, {"gutter", 0}})
      SetWordAttribute(old, key, base::NumberToString(value));
  }
  if (original.width != next.width || original.height != next.height || original.landscape != next.landscape) {
    auto* size = Property(section, "pgSz", " pgMar paperSrc pgBorders lnNumType pgNumType cols formProt vAlign noEndnote titlePg textDirection bidi rtlGutter docGrid printerSettings sectPrChange ");
    SetWordAttribute(size, "w", base::NumberToString(next.width));
    SetWordAttribute(size, "h", base::NumberToString(next.height));
    SetWordAttribute(size, "orient", next.landscape ? "landscape" : "portrait");
    if (std::minmax(original.width, original.height) != std::minmax(next.width, next.height))
      RemoveAttributes(size, {"code"});
  }
  auto distance = [&](std::string_view attr, int before, int after) {
    if (before == after) return;
    if (!margin) {
      margin = Property(section, "pgMar", " paperSrc pgBorders lnNumType pgNumType cols formProt vAlign noEndnote titlePg textDirection bidi rtlGutter docGrid printerSettings sectPrChange ");
      for (auto [key, value] : {std::pair{"top", next.top}, {"bottom", next.bottom}, {"left", next.left},
           {"right", next.right}, {"header", next.header}, {"footer", next.footer}, {"gutter", 0}})
        SetWordAttribute(margin, key, base::NumberToString(value));
    } else {
      SetWordAttribute(margin, attr, base::NumberToString(after));
    }
  };
  distance("left", original.left, next.left);
  distance("right", original.right, next.right);
  distance("top", original.top, next.top);
  distance("bottom", original.bottom, next.bottom);
  distance("header", original.header, next.header);
  distance("footer", original.footer, next.footer);
}

// Materialize new stories in the same directory as their source so all
// relative targets in a copied .rels part retain their original meaning.
std::string StoryRelsPath(const std::string& part) {
  auto start = part.rfind('/') + 1;
  return part.substr(0, start) + "_rels/" + part.substr(start) + ".rels";
}

std::string CreateStoryPart(Model& model, bool header, const std::string& source, Node* body, int& sequence) {
  auto& package = *model.package;
  const auto& parent = source.empty() ? package.main : source;
  const std::string dir = parent.substr(0, parent.rfind('/') + 1);
  const std::string role = header ? "header" : "footer";
  std::string path;
  do {
    path = dir + "crOffice-" + role + base::NumberToString(++sequence) + ".xml";
  } while (!package.FindPart(path).empty() || !package.FindPart(StoryRelsPath(path)).empty());
  std::string xml;
  if (source.empty()) {
    const std::string tag = header ? "hdr" : "ftr";
    xml = "<w:" + tag + " xmlns:w=\"" + body->uri + "\"><w:p/></w:" + tag + ">";
  } else {
    if (!package.Part(source)) return {};
    xml = package.xml.at(source)->Serialize();
    auto rels = package.FindPart(StoryRelsPath(source));
    if (!rels.empty()) {
      if (!package.Part(rels) || !package.AddPart(StoryRelsPath(path), package.xml.at(rels)->Serialize(), package.Type(rels))) return {};
      model.modified.insert(StoryRelsPath(path));
    }
  }
  if (!package.AddPart(path, std::move(xml),
      "application/vnd.openxmlformats-officedocument.wordprocessingml." + role + "+xml")) return {};
  model.modified.insert(path);
  model.modified.insert("[Content_Types].xml");
  return path;
}

std::string EnsureWordRelationship(Model& model, Node* owner, const std::string& role, const std::string& part, const std::string* external_source = nullptr, std::string custom_type = {}) {
  std::string id;
  const std::string ns = owner->uri == "http://purl.oclc.org/ooxml/wordprocessingml/main" ?
      "http://purl.oclc.org/ooxml/officeDocument/relationships" :
      "http://schemas.openxmlformats.org/officeDocument/2006/relationships";
  const auto type = custom_type.empty() ? ns + "/" + role : std::move(custom_type);
  auto* links = &model.links;
  if (external_source && *external_source != model.package->main) {
    auto [entry, first] = model.word_story_relationships.try_emplace(*external_source);
    if (first && !model.package->ReadLinks(*external_source, entry->second)) return {};
    links = &entry->second;
  }
  for (const auto& [key, rel] : *links) {
    if (rel.target == part && rel.external == (external_source != nullptr) &&
        (rel.type == type || (!external_source && rel.Is(role)))) return key;
  }
  auto path = StoryRelsPath(external_source ? *external_source : model.package->main);
  auto actual = model.package->FindPart(path);
  if (!actual.empty()) path = actual;
  else {
    if (!model.package->AddPart(path,
      "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\"/>",
      "application/vnd.openxmlformats-package.relationships+xml")) return {};
    model.modified.insert("[Content_Types].xml");
  }
  auto* root = model.package->Part(path);
  if (!root) return {};
  size_t number = links->size();
  do { id = "rIdCrOffice" + base::NumberToString(++number); } while (links->contains(id));
  auto* rel = root->Add("Relationship");
  rel->SetAttr("Id", id);
  rel->SetAttr("Type", type);
  rel->SetAttr("Target", external_source ? part : "/" + part);
  if (external_source) rel->SetAttr("TargetMode", "External");
  links->emplace(id, Relationship{type, part, external_source != nullptr});
  model.modified.insert(path);
  return id;
}

bool SetStoryReference(Model& model, Node* section, bool header, const std::string& kind, const std::string& part) {
  const std::string role = header ? "header" : "footer";
  const auto id = EnsureWordRelationship(model, section, role, part);
  if (id.empty()) return false;
  Node* ref = nullptr;
  for (auto* existing : section->All(W, role + "Reference"))
    if (Val(existing, "type") == kind) { ref = existing; break; }
  if (!ref) {
    Node* before = nullptr;
    for (const auto& child : section->children) {
      if (child->name.empty() || child->Is(W, "headerReference") || (!header && child->Is(W, "footerReference"))) continue;
      before = child.get();
      break;
    }
    ref = section->Add(role + "Reference", before);
    SetWordAttribute(ref, "type", kind);
  }
  const auto& type = model.links.at(id).type;
  const auto ns = type.substr(0, type.rfind('/'));
  ref->SetAttr("xmlns:crOfficeRel", ns, "http://www.w3.org/2000/xmlns/");
  ref->SetAttr("crOfficeRel:id", id, ns);
  model.modified.insert(model.package->main);
  return true;
}

bool PrepareStoryParts(Model& model, Node* body, std::vector<Node*>& sections, DocumentEdits& edits,
                       std::set<Node*>& changed_sections) {
  if (edits.new_stories.empty()) return true;
  using Slot = std::pair<bool, std::string>;
  std::map<size_t, std::map<Slot, std::string>> requested;
  std::set<size_t> enable_first;
  std::map<std::string, std::string> aliases;
  int sequence = 0;
  // A first-page copy can depend on a default story created earlier in the same session.
  while (aliases.size() < edits.new_stories.size()) {
    auto prior = aliases.size();
    for (const auto& [key, setup] : edits.new_stories) {
      if (aliases.contains(key)) continue;
      if (setup.section >= sections.size()) return false;
      if (edits.new_stories.contains(setup.source) && !aliases.contains(setup.source)) continue;
      const auto source = aliases.contains(setup.source) ? aliases.at(setup.source) : setup.source;
      auto part = CreateStoryPart(model, setup.header, source, body, sequence);
      if (part.empty()) return false;
      aliases[key] = part;
      if (auto node = edits.stories.extract(key); !node.empty()) {
        node.key() = part;
        edits.stories.insert(std::move(node));
      }
      if (auto node = edits.story_styles.extract(key); !node.empty()) {
        node.key() = part;
        edits.story_styles.insert(std::move(node));
      }
    }
    if (prior == aliases.size()) return false;
  }
  // Multiple edits can rebind one slot (e.g. enabling even pages and then
  // replacing a rich header). Its newest key sorts after the previous key.
  // Choose bindings after all copy dependencies have been materialized.
  for (const auto& [key, setup] : edits.new_stories) {
    requested[setup.section][{setup.header, setup.kind}] = aliases.at(key);
    if (setup.enable_first) {
      enable_first.insert(setup.section);
      requested[setup.section].try_emplace({!setup.header, "first"}, setup.companion);
    }
  }
  // An explicit reference ends inheritance. Restore the original effective
  // reference at the next section if it would otherwise inherit our new one.
  std::map<Slot, std::string> original, effective;
  std::map<bool, std::string> blanks;
  for (size_t i = 0; i < sections.size(); ++i) {
    auto*& section = sections[i];
    for (bool header : {false, true}) {
      if (!section) continue;
      for (auto* ref : section->All(W, header ? "headerReference" : "footerReference")) {
        auto link = model.links.find(Attr(ref, "id", Ns::kOfficeRel));
        if (link == model.links.end()) continue;
        Slot slot{header, Val(ref, "type")};
        original[slot] = effective[slot] = link->second.target;
      }
    }
    auto desired = original;
    if (auto found = requested.find(i); found != requested.end())
      for (const auto& [slot, path] : found->second)
        desired[slot] = aliases.contains(path) ? aliases.at(path) : path;
    // Slots which were originally absent must also cease inheriting.
    for (const auto& [slot, path] : effective) desired.try_emplace(slot);
    auto prepare = [&]() {
      if (!section) section = body->Add("sectPr");
      if (!changed_sections.insert(section).second) return true;
      if (section->First(W, "sectPrChange")) return false;
      for (Node* p = section->parent; p && p != body; p = p->parent) {
        if (p->Is(W, "sdt") || p->Is(W, "ins") || p->Is(W, "moveTo") || IsAlternate(*p) ||
            (p->Is(W, "pPr") && p->First(W, "pPrChange"))) return false;
      }
      TrackSectionFormatting(model, section);
      return true;
    };
    if (enable_first.contains(i)) {
      if (!prepare()) return false;
      if (auto* previous = First(section->First(W, "sectPrChange"), W, "sectPr"); previous && !previous->First(W, "titlePg"))
        SetWordValue(Property(previous, "titlePg", " textDirection bidi rtlGutter docGrid printerSettings "), "0");
      SetWordValue(Property(section, "titlePg", " textDirection bidi rtlGutter docGrid printerSettings sectPrChange "), "1");
      model.modified.insert(model.package->main);
    }
    for (const auto& [slot, path] : desired) {
      if (effective[slot] == path) continue;
      if (!prepare()) return false;
      auto target = path;
      if (target.empty()) {
        auto& blank = blanks[slot.first];
        if (blank.empty()) blank = CreateStoryPart(model, slot.first, {}, body, sequence);
        target = blank;
      }
      if (target.empty() || !SetStoryReference(model, section, slot.first, slot.second, target)) return false;
      effective[slot] = path;
    }
  }
  return true;
}

void WriteRunFormatting(Node* formatting, const Run& run, const Run& inherited);

void WriteParagraphProperties(Node* paragraph, const WordParagraphEdit& edit, Model* model = nullptr,
                              const std::string* style = nullptr) {
  const auto& [alignment, patch, bidi, cell_mark] = edit;
  if (alignment.empty() && patch.empty() && !style && !cell_mark) return;
  auto* props = paragraph->First(W, "pPr");
  if (!props) props = paragraph->Add("pPr", paragraph->children.empty() ? nullptr : paragraph->children.front().get());
  if (cell_mark)
    WriteRunFormatting(Property(props, "rPr", " sectPr pPrChange "), cell_mark->formatted, cell_mark->inherited);
  if (model && model->doc->track_revisions && model->doc->track_formatting) {
    auto previous = props->Clone();
    std::erase_if(previous->children, [](const auto& child) {
      return child->Is(W, "sectPr") || child->Is(W, "rPr") || child->Is(W, "pPrChange");
    });
    auto* change = props->Add("pPrChange");
    model->StampRevision(change);
    change->Insert(std::move(previous));
  }
  if (style) {
    auto* current = props->First(W, "pStyle");
    if (!current) current = props->Add("pStyle", props->children.empty() ? nullptr : props->children.front().get());
    SetWordValue(current, *style);
  }
  constexpr std::string_view after_ind = " contextualSpacing mirrorIndents suppressOverlap jc textDirection textAlignment textboxTightWrap outlineLvl divId cnfStyle rPr sectPr pPrChange ";
  constexpr std::string_view after_break = " framePr widowControl numPr suppressLineNumbers pBdr shd tabs suppressAutoHyphens kinsoku wordWrap overflowPunct topLinePunct autoSpaceDE autoSpaceDN bidi adjustRightInd snapToGrid spacing ind contextualSpacing mirrorIndents suppressOverlap jc textDirection textAlignment textboxTightWrap outlineLvl divId cnfStyle rPr sectPr pPrChange ";
  using P = ParagraphProperty;
  for (const auto& [key, value] : patch) {
    auto number = base::NumberToString(value);
    if (key == P::kBefore || key == P::kAfter || key == P::kExact || key == P::kMultiple) {
      auto* spacing = Property(props, "spacing", " ind" + std::string(after_ind));
      if (key == P::kExact || key == P::kMultiple) {
        SetWordAttribute(spacing, "line", number);
        SetWordAttribute(spacing, "lineRule", key == P::kExact ? "exact" : "auto");
      } else {
        const bool before = key == P::kBefore;
        // Explicit zero suppresses a non-zero line unit inherited from a style.
        SetWordAttribute(spacing, before ? "beforeLines" : "afterLines", "0");
        SetWordAttribute(spacing, before ? "beforeAutospacing" : "afterAutospacing", "0");
        SetWordAttribute(spacing, before ? "before" : "after", number);
      }
    } else if (key == P::kContextualSpacing) {
      SetWordValue(Property(props, "contextualSpacing", " mirrorIndents suppressOverlap jc textDirection textAlignment textboxTightWrap outlineLvl divId cnfStyle rPr sectPr pPrChange "), number);
    } else if (key == P::kKeepNext || key == P::kPageBreak) {
      auto* flag = key == P::kPageBreak ? Property(props, "pageBreakBefore", after_break) :
          Property(props, "keepNext", " keepLines pageBreakBefore" + std::string(after_break));
      SetWordValue(flag, number);
    } else {
      auto* ind = Property(props, "ind", after_ind);
      if (key == P::kLeft || key == P::kRight || key == P::kLeftChars || key == P::kRightChars) {
        const bool left = key == P::kLeft || key == P::kLeftChars;
        const bool start = left != bidi;
        const char* physical = left ? "left" : "right";
        const char* logical = start ? "start" : "end";
        const std::string physical_chars = std::string(physical) + "Chars";
        const std::string logical_chars = std::string(logical) + "Chars";
        const bool use_logical = !Val(ind, logical).empty() || !Val(ind, logical_chars).empty() ||
            props->uri == "http://purl.oclc.org/ooxml/wordprocessingml/main";
        RemoveAttributes(ind, {physical_chars, logical_chars});
        const bool characters = key == P::kLeftChars || key == P::kRightChars;
        SetWordAttribute(ind, use_logical ? logical_chars : physical_chars, characters ? number : "0");
        if (!characters) {
          SetWordAttribute(ind, use_logical ? logical : physical, number);
          if (use_logical) RemoveAttributes(ind, {physical});
        }
      } else {
        RemoveAttributes(ind, {"firstLine", "firstLineChars", "hanging", "hangingChars"});
        std::string attr = value < 0 ? "hanging" : "firstLine";
        if (key == P::kFirstChars) attr += "Chars";
        else SetWordAttribute(ind, attr + "Chars", "0");
        SetWordAttribute(ind, attr, base::NumberToString(std::abs(value)));
      }
    }
  }
  if (!alignment.empty()) SetWordValue(Property(props, "jc", " textDirection textAlignment textboxTightWrap outlineLvl divId cnfStyle rPr sectPr pPrChange "), alignment);
}

// Reapplying an automatically updated paragraph style promotes direct paragraph
// properties and character properties shared by every text run in the selection.
void ReapplyWordStyle(Model& model, Styles& styles, const Block& block, Node* paragraph,
                      const std::string& id) {
  auto* definition = styles.by_id.at(id);
  auto* enabled = definition->First(W, "autoRedefine");
  if (id == block.style && enabled && On(Val(enabled))) {
    bool changed = false;
    auto simple = [](const Node& property) {
      return property.children.empty() && std::ranges::all_of(property.attrs, [](const auto& attr) {
        return Namespace(attr.uri) == W;
      });
    };
    auto retire = [&](Node* node) { model.removed_word_nodes.push_back(node->parent->Take(node)); };
    auto merge = [&](Node* target, Node* source, std::string_view order) {
      const auto tag = source->Local();
      const auto position = order.find(" " + std::string(tag) + " ");
      if (position == order.npos) return;
      auto* property = Property(target, tag, order.substr(position + tag.size() + 1));
      constexpr std::string_view flags =
          " keepNext keepLines pageBreakBefore widowControl suppressAutoHyphens bidi snapToGrid contextualSpacing mirrorIndents dstrike ";
      if (Val(source).empty() && flags.contains(" " + std::string(tag) + " ")) RemoveAttributes(property, {"val"});
      for (const auto& attr : source->attrs) {
        if (Namespace(attr.uri) == W)
          SetWordAttribute(property, std::string_view(attr.name).substr(attr.name.rfind(':') + 1), attr.value);
      }
      changed = true;
    };
    constexpr std::string_view paragraph_order =
        " keepNext keepLines pageBreakBefore widowControl suppressAutoHyphens bidi snapToGrid spacing ind contextualSpacing mirrorIndents jc textAlignment outlineLvl ";
    if (auto* props = paragraph->First(W, "pPr")) {
      std::vector<Node*> promoted;
      for (const auto& child : props->children) {
        if (Namespace(child->uri) != W || !simple(*child) || !paragraph_order.contains(" " + std::string(child->Local()) + " ")) continue;
        merge(Property(definition, "pPr", " rPr tblPr trPr tcPr tblStylePr "), child.get(),
            " pStyle keepNext keepLines pageBreakBefore framePr widowControl numPr suppressLineNumbers pBdr shd tabs suppressAutoHyphens kinsoku wordWrap overflowPunct topLinePunct autoSpaceDE autoSpaceDN bidi adjustRightInd snapToGrid spacing ind contextualSpacing mirrorIndents suppressOverlap jc textDirection textAlignment textboxTightWrap outlineLvl divId cnfStyle ");
        promoted.push_back(child.get());
      }
      for (auto* child : promoted) retire(child);
    }
    std::set<Node*> run_props;
    std::vector<Node*> containers{paragraph};
    while (!containers.empty()) {
      auto* container = containers.back();
      containers.pop_back();
      for (const auto& child : container->children) {
        if (Namespace(child->uri) != W) continue;
        if (child->Is(W, "r")) {
          if (std::ranges::any_of(child->children, [](const auto& item) {
            return !item->name.empty() && !item->Is(W, "rPr") && !item->Is(W, "fldChar") && !item->Is(W, "instrText");
          })) run_props.insert(child->First(W, "rPr"));
        } else {
          constexpr std::string_view wrappers = " hyperlink ins smartTag sdt sdtContent customXml fldSimple moveTo dir bdo ";
          if (wrappers.contains(" " + std::string(child->Local()) + " ")) containers.push_back(child.get());
        }
      }
    }
    constexpr std::string_view run_order = " rFonts b bCs i iCs caps smallCaps strike dstrike color spacing position sz szCs highlight u vertAlign ";
    if (!run_props.empty() && !run_props.contains(nullptr)) {
      Run parent = styles.base;
      styles.Apply(Val(definition->First(W, "basedOn")), parent, nullptr);
      std::vector<std::string> promoted;
      for (const auto& direct : (*run_props.begin())->children) {
        const auto tag = direct->Local();
        if (Namespace(direct->uri) != W || !simple(*direct) || !run_order.contains(" " + std::string(tag) + " ")) continue;
        if (!std::ranges::all_of(run_props, [&](Node* props) {
          auto* other = props->First(W, tag);
          return other && SameRichNode(*direct, *other);
        })) continue;
        auto* format = Property(definition, "rPr", " tblPr trPr tcPr tblStylePr ");
        merge(format, direct.get(),
            " rStyle rFonts b bCs i iCs caps smallCaps strike dstrike outline shadow emboss imprint noProof snapToGrid vanish webHidden color spacing w kern position sz szCs highlight u effect bdr shd fitText vertAlign rtl cs em lang eastAsianLayout specVanish oMath ");
        promoted.emplace_back(tag);
        // Bold, italic and their relatives toggle the inherited value in styles.
        std::optional<bool> inherited;
        if (tag == "b") inherited = parent.bold;
        else if (tag == "bCs") inherited = parent.complex_bold;
        else if (tag == "i") inherited = parent.italic;
        else if (tag == "iCs") inherited = parent.complex_italic;
        else if (tag == "caps") inherited = parent.all_caps;
        else if (tag == "smallCaps") inherited = parent.small_caps;
        else if (tag == "strike") inherited = parent.strike;
        if (inherited) SetWordValue(format->First(W, tag), On(Val(direct.get())) != *inherited ? "1" : "0");
      }
      // A character style can still override the newly promoted paragraph style.
      for (auto* props : run_props) if (!props->First(W, "rStyle"))
        for (const auto& tag : promoted) retire(props->First(W, tag));
    }
    if (changed) model.modified.insert(Related(model.links, "styles")->target);
  }
  WriteParagraphProperties(paragraph, {}, &model, &id);
}

void SetFlag(Node* props, std::string_view flag, bool enabled) {
  Node* node = props->First(W, flag);
  if (!node) {
    Node* before = nullptr;
    for (const auto& child : props->children) {
      if (child->name.empty() || child->Is(W, "rStyle") || child->Is(W, "rFonts") ||
          (flag != "b" && child->Is(W, "b")) ||
          ((flag == "i" || flag == "iCs") && child->Is(W, "bCs")) || (flag == "iCs" && child->Is(W, "i"))) continue;
      before = child.get();
      break;
    }
    node = props->Add(flag, before);
  }
  SetWordValue(node, enabled ? "1" : "0");
}

void WriteText(Node* run, Node* before, std::u16string_view text) {
  while (!text.empty()) {
    size_t end = text.find_first_of(u"\n\t\u00ad\u2011");
    if (end != 0) run->Add("t", before)->SetText(base::UTF16ToUTF8(text.substr(0, end)), true);
    if (end == text.npos) break;
    if (text[end] == u'\t') run->Add("tab", before);
    else if (text[end] == u'\u00ad') run->Add("softHyphen", before);
    else if (text[end] == u'\u2011') run->Add("noBreakHyphen", before);
    else run->Add("br", before);
    text.remove_prefix(end + 1);
  }
}

void WriteRunFormatting(Node* formatting, const Run& run, const Run& inherited) {
  if (run.character_style != inherited.character_style) {
    auto* style = formatting->First(W, "rStyle");
    if (run.character_style.empty()) {
      if (style) formatting->Take(style);
    } else {
      if (!style) style = formatting->Add("rStyle", formatting->children.empty() ? nullptr : formatting->children.front().get());
      SetWordValue(style, run.character_style);
    }
  }
  if (run.emphasis != inherited.emphasis) {
    constexpr std::array names{"none", "dot", "circle", "comma", "underDot"};
    SetWordValue(Property(formatting, "em", " lang eastAsianLayout specVanish oMath rPrChange "),
                 names[static_cast<size_t>(run.emphasis)]);
  }
  if (run.rotated_text != inherited.rotated_text)
    SetWordAttribute(Property(formatting, "eastAsianLayout", " specVanish oMath rPrChange "), "vert", run.rotated_text ? "1" : "0");
  if (run.fit_text != inherited.fit_text) {
    if (run.fit_text) {
      auto* fit = Property(formatting, "fitText", " vertAlign rtl cs em lang eastAsianLayout specVanish oMath rPrChange ");
      SetWordValue(fit, base::NumberToString(run.fit_text->second));
      SetWordAttribute(fit, "id", base::NumberToString(run.fit_text->first));
    } else if (auto* fit = formatting->First(W, "fitText")) formatting->Take(fit);
  }
  if (run.snap_to_grid != inherited.snap_to_grid)
    SetWordValue(Property(formatting, "snapToGrid", " vanish webHidden color spacing w kern position sz szCs highlight u effect bdr shd fitText vertAlign rtl cs em lang eastAsianLayout specVanish oMath rPrChange "), run.snap_to_grid ? "1" : "0");
  if (run.underline != inherited.underline || run.slide_underline != inherited.slide_underline ||
      run.heavy_underline != inherited.heavy_underline || run.underline_color != inherited.underline_color) {
    auto* underline = Property(formatting, "u", " effect bdr shd fitText vertAlign rtl cs em lang eastAsianLayout specVanish oMath rPrChange ");
    auto name = Run::UnderlineName(run.underline);
    if (run.underline == Run::Underline::kSingle) {
      for (const auto& style : kWordUnderlines)
        if (run.slide_underline == style.pattern && run.heavy_underline == style.heavy) name = style.name;
    }
    SetWordValue(underline, std::string(name));
    if (run.underline_color != inherited.underline_color ||
        (run.underline_color && Val(underline, "color").empty() && Val(underline, "themeColor").empty())) {
      RemoveAttributes(underline, {"themeColor", "themeTint", "themeShade"});
      SetWordAttribute(underline, "color", run.underline_color ?
          base::StringPrintf("%06X", *run.underline_color & 0xffffff) : "auto");
    }
  }
  if (run.all_caps != inherited.all_caps)
    SetWordValue(Property(formatting, "caps", " smallCaps strike dstrike outline shadow emboss imprint noProof snapToGrid vanish webHidden color spacing w kern position sz szCs highlight u effect bdr shd fitText vertAlign rtl cs em lang eastAsianLayout specVanish oMath rPrChange "), run.all_caps ? "1" : "0");
  if (run.small_caps != inherited.small_caps)
    SetWordValue(Property(formatting, "smallCaps", " strike dstrike outline shadow emboss imprint noProof snapToGrid vanish webHidden color spacing w kern position sz szCs highlight u effect bdr shd fitText vertAlign rtl cs em lang eastAsianLayout specVanish oMath rPrChange "), run.small_caps ? "1" : "0");
  if (run.double_strike != inherited.double_strike)
    SetWordValue(Property(formatting, "dstrike", " outline shadow emboss imprint noProof snapToGrid vanish webHidden color spacing w kern position sz szCs highlight u effect bdr shd fitText vertAlign rtl cs em lang eastAsianLayout specVanish oMath rPrChange "), run.double_strike ? "1" : "0");
  if (run.word_position != inherited.word_position)
    SetWordValue(Property(formatting, "position", " sz szCs highlight u effect bdr shd fitText vertAlign rtl cs em lang eastAsianLayout specVanish oMath rPrChange "), base::NumberToString(run.word_position));
  if (run.tracking != inherited.tracking)
    SetWordValue(Property(formatting, "spacing", " w kern position sz szCs highlight u effect bdr shd fitText vertAlign rtl cs em lang eastAsianLayout specVanish oMath rPrChange "), base::NumberToString(base::ClampRound(run.tracking * 15)));
  if (run.strike != inherited.strike)
    SetWordValue(Property(formatting, "strike", " dstrike outline shadow emboss imprint noProof snapToGrid vanish webHidden color spacing w kern position sz szCs highlight u effect bdr shd fitText vertAlign rtl cs em lang eastAsianLayout specVanish oMath rPrChange "), run.strike ? "1" : "0");
  if (run.highlight != inherited.highlight) {
    std::string value = "none";
    for (auto [name, rgb] : kWordHighlights)
      if (run.highlight == rgb) value = name;
    SetWordValue(Property(formatting, "highlight", " u effect bdr shd fitText vertAlign rtl cs em lang eastAsianLayout specVanish oMath rPrChange "), value);
  }
  auto extension = [&](std::string_view name) {
    auto* node = Word14Child(formatting, name);
    if (!node) {
      node = formatting->Add(name);
      node->name = "crWord14:" + std::string(name);
      node->uri = kWord14;
      const std::string mc = "http://schemas.openxmlformats.org/markup-compatibility/2006";
      node->SetAttr("xmlns:crMc", mc, "http://www.w3.org/2000/xmlns/");
      node->SetAttr("crMc:Ignorable", "crWord14", mc);
    }
    node->SetAttr("xmlns:crWord14", std::string(kWord14), "http://www.w3.org/2000/xmlns/");
    return node;
  };
  if (run.contextual_alternates != inherited.contextual_alternates)
    extension("cntxtAlts")->SetAttr("crWord14:val", run.contextual_alternates.value_or(false) ? "1" : "0", std::string(kWord14));
  if (run.stylistic_sets != inherited.stylistic_sets) {
    auto* sets = extension("stylisticSets");
    std::erase_if(sets->children, [](const auto& child) { return child->uri == kWord14 && child->Local() == "styleSet"; });
    for (unsigned id = 1; id <= 20; ++id) {
      if (!(run.stylistic_sets & (1u << (id - 1)))) continue;
      auto* entry = sets->Add("styleSet");
      entry->name = "crWord14:styleSet";
      entry->uri = kWord14;
      entry->SetAttr("crWord14:id", base::NumberToString(id), std::string(kWord14));
    }
  }
  if (run.numeric_form != inherited.numeric_form) {
    const char* form = run.numeric_form == Run::NumericForm::kLining ? "lining" :
                       run.numeric_form == Run::NumericForm::kOldStyle ? "oldStyle" : "default";
    extension("numForm")->SetAttr("crWord14:val", form, std::string(kWord14));
  }
  if (run.numeric_spacing != inherited.numeric_spacing) {
    const char* mode = run.numeric_spacing == Run::NumericSpacing::kTabular ? "tabular" :
                       run.numeric_spacing == Run::NumericSpacing::kProportional ? "proportional" : "default";
    extension("numSpacing")->SetAttr("crWord14:val", mode, std::string(kWord14));
  }
  if ((run.text_line != inherited.text_line || run.outline_style != inherited.outline_style) && !Word14Child(formatting, "textOutline")) {
    auto* outline = extension("textOutline");
    if (run.outline_style && run.outline_style->source) {
      auto copy = [&](auto&& self, const Node& from, Node& to) -> void {
        for (const auto& attr : from.attrs) to.SetAttr("crWord14:" + attr.name, attr.value, std::string(kWord14));
        for (const auto& child : from.children) self(self, *child, *to.Add(child->Local()));
      };
      copy(copy, *run.outline_style->source, *outline);
    } else if (run.text_line) {
      const auto [color, width] = *run.text_line;
      outline->SetAttr("crWord14:w", base::NumberToString(base::ClampRound(width * 9525.)), std::string(kWord14));
      auto* ink = outline->Add("solidFill")->Add("srgbClr");
      ink->SetAttr("crWord14:val", base::StringPrintf("%06X", color & 0xffffff), std::string(kWord14));
      if (SkColorGetA(color) < 255) ink->Add("alpha")->SetAttr("crWord14:val",
          base::NumberToString((SkColorGetA(color) * 100000 + 127) / 255), std::string(kWord14));
    } else outline->Add("noFill");
  }
  if (run.text_no_fill && !inherited.text_no_fill && !Word14Child(formatting, "textFill"))
    extension("textFill")->Add("noFill");
  const bool replace_fill = (inherited.text_no_fill || inherited.text_gradient) && !run.text_no_fill && !run.text_gradient;
  if (run.rgb && (run.rgb != inherited.rgb || run.text_alpha != inherited.text_alpha || replace_fill)) {
    auto* fill = Word14Child(formatting, "textFill");
    if (!fill && (replace_fill || run.text_alpha != inherited.text_alpha)) fill = extension("textFill");
    if (fill && !run.text_gradient && !run.text_no_fill) {
      fill->children.clear();
      auto* rgb = fill->Add("solidFill")->Add("srgbClr");
      // Attributes need an explicit prefix even under a default namespace.
      rgb->SetAttr("xmlns:crWord14", std::string(kWord14), "http://www.w3.org/2000/xmlns/");
      rgb->SetAttr("crWord14:val", base::StringPrintf("%06X", *run.rgb), std::string(kWord14));
      if (run.text_alpha < 255) rgb->Add("alpha")->SetAttr("crWord14:val",
          base::NumberToString((run.text_alpha * 100000 + 127) / 255), std::string(kWord14));
    }
    auto* color = Property(formatting, "color", " spacing w kern position sz szCs highlight u effect bdr shd fitText vertAlign rtl cs em lang eastAsianLayout specVanish oMath rPrChange ");
    RemoveAttributes(color, {"themeColor", "themeTint", "themeShade"});
    SetWordValue(color, base::StringPrintf("%06X", *run.rgb));
  }
  if (run.baseline != inherited.baseline) {
    auto* align = Property(formatting, "vertAlign", " rtl cs em lang eastAsianLayout specVanish oMath rPrChange ");
    SetWordValue(align, run.baseline == Run::Baseline::kSuperscript ? "superscript" :
                        run.baseline == Run::Baseline::kSubscript ? "subscript" : "baseline");
  }
  if (FontChanged(run, inherited)) WriteTypeface(formatting, run);
  constexpr std::string_view after_size = " szCs highlight u effect bdr shd fitText vertAlign rtl cs em lang eastAsianLayout specVanish oMath rPrChange ";
  if (run.half_points != inherited.half_points && run.half_points)
    SetWordValue(Property(formatting, "sz", after_size), base::NumberToString(run.half_points));
  if (run.complex_half_points != inherited.complex_half_points && run.complex_half_points)
    SetWordValue(Property(formatting, "szCs", after_size), base::NumberToString(run.complex_half_points));
  if (run.bold != inherited.bold) SetFlag(formatting, "b", run.bold);
  if (run.complex_bold != inherited.complex_bold) SetFlag(formatting, "bCs", run.complex_bold);
  if (run.complex_italic != inherited.complex_italic) SetFlag(formatting, "iCs", run.complex_italic);
  if (run.italic != inherited.italic) SetFlag(formatting, "i", run.italic);
}

// Enclose just this emitted run. When retargeting part of an imported link,
// retain the old link and its relationship on both sides of the edited text.
bool WriteWordLink(Model& model, Node* span, const Run& run) {
  if (!run.edited_bookmark) return true;
  const auto& target = *run.edited_bookmark;
  std::string rid;
  if (target.starts_with(kExternalLink)) {
    // Header and footer links belong to their own relationship part.
    auto* root = span;
    while (root->parent) root = root->parent;
    auto part = std::ranges::find_if(model.package->xml, [&](const auto& entry) { return entry.second && entry.second->root.get() == root; });
    if (part == model.package->xml.end()) return false;
    rid = EnsureWordRelationship(model, span, "hyperlink", target.substr(1), &part->first);
    if (rid.empty()) return false;
  }
  auto set_target = [&](Node* link) {
    if (rid.empty()) SetWordAttribute(link, "anchor", target);
    else {
      const std::string ns = span->uri.starts_with("http://purl.") ? "http://purl.oclc.org/ooxml/officeDocument/relationships" :
          "http://schemas.openxmlformats.org/officeDocument/2006/relationships";
      link->SetAttr("xmlns:crOfficeRel", ns, "http://www.w3.org/2000/xmlns/");
      link->SetAttr("crOfficeRel:id", rid, ns);
    }
  };
  Node* parent = span->parent;
  Node* old = parent;
  while (old && !old->Is(W, "p") && !old->Is(W, "hyperlink")) old = old->parent;
  if (!old || !old->Is(W, "hyperlink")) {
    if (target.empty()) return true;
    auto* link = parent->Add("hyperlink", span);
    set_target(link);
    link->Insert(parent->Take(span));
    return true;
  }
  std::unique_ptr<Node> prefix, selected;
  Node* branch = span;
  for (Node* ancestor = parent;; ancestor = ancestor->parent) {
    auto before = ancestor->Clone(false);
    while (ancestor->children.front().get() != branch)
      before->Insert(ancestor->Take(ancestor->children.front().get()));
    if (prefix) before->Insert(std::move(prefix));
    if (!selected) selected = ancestor->Take(span);
    if (ancestor == old) {
      if (!before->children.empty()) old->parent->Insert(std::move(before), old);
      if (target.empty()) {
        InheritWordNamespaces(*selected, *old);
        old->parent->Insert(std::move(selected), old);
        return true;
      }
      auto* link = old->parent->Add("hyperlink", old);
      InheritWordNamespaces(*link, *old);
      set_target(link);
      link->Insert(std::move(selected));
      return true;
    }
    if (!before->children.empty()) prefix = std::move(before);
    auto wrapper = ancestor->Clone(false);
    wrapper->Insert(std::move(selected));
    selected = std::move(wrapper);
    branch = ancestor;
  }
}

// Update original leaves through the same revision-aware writer as the
// body. New footer fields are paragraph children, outside existing fields,
// hyperlinks and positioned tab runs.
bool WriteStoryEdit(Model& model, Binding& binding, const Block& block, const BlockEdit& edit) {
  auto suffix = std::ranges::find(edit.runs, true, &Run::story_suffix);
  if (suffix == edit.runs.end()) return model.UpdateWord(binding, block, edit);
  auto original = edit;
  original.runs.erase(original.runs.begin() + (suffix - edit.runs.begin()), original.runs.end());
  if (!model.UpdateWord(binding, block, original)) return false;
  Node* container = binding.container;
  if (model.doc->track_revisions) {
    container = container->Add("ins");
    model.StampRevision(container);
  }
  for (; suffix != edit.runs.end(); ++suffix) {
    const auto& run = *suffix;
    if (!run.story_suffix || run.text.empty()) continue;
    auto field_char = [&](std::string type) {
      auto* mark = container->Add("r")->Add("fldChar");
      SetWordAttribute(mark, "fldCharType", std::move(type));
      return mark;
    };
    if (!run.field_code.empty()) {
      if (run.field_code != "PAGE" && run.field_code != "NUMPAGES" && run.field_code != "SECTIONPAGES" && run.field_code != "SECTION") return false;
      SetWordAttribute(field_char("begin"), "dirty", "true");
      container->Add("r")->Add("instrText")->SetText(" " + run.field_code + " ", true);
      field_char("separate");
    }
    auto* span = container->Add("r");
    auto* props = span->Add("rPr");
    WriteRunFormatting(props, run, block.mark);
    WriteText(span, nullptr, run.text);
    if (!WriteWordLink(model, span, run)) return false;
    if (!run.field_code.empty()) field_char("end");
  }
  return true;
}

bool ChangedFormatting(const Run& run, const Run& original) {
  return run.contextual_alternates != original.contextual_alternates || run.stylistic_sets != original.stylistic_sets || run.numeric_form != original.numeric_form || run.numeric_spacing != original.numeric_spacing || run.text_line != original.text_line || run.outline_style != original.outline_style ||
         run.rotated_text != original.rotated_text || run.character_style != original.character_style || run.emphasis != original.emphasis || run.fit_text != original.fit_text || run.all_caps != original.all_caps || run.small_caps != original.small_caps || run.tracking != original.tracking || run.word_position != original.word_position || run.double_strike != original.double_strike || run.snap_to_grid != original.snap_to_grid || run.underline != original.underline ||
         run.slide_underline != original.slide_underline || run.heavy_underline != original.heavy_underline ||
         run.underline_color != original.underline_color || run.strike != original.strike || run.highlight != original.highlight || run.baseline != original.baseline || run.text_gradient != original.text_gradient || run.text_alpha != original.text_alpha || run.text_no_fill != original.text_no_fill || run.rgb != original.rgb || run.bold != original.bold || run.italic != original.italic || run.complex_bold != original.complex_bold ||
         run.complex_italic != original.complex_italic || FontChanged(run, original) ||
         run.half_points != original.half_points || run.complex_half_points != original.complex_half_points;
}

void CollectIds(Node* node, std::set<int>& ids) {
  int id;
  if (base::StringToInt(Val(node, "id"), &id) && id >= 0) ids.insert(id);
  for (const auto& child : node->children) CollectIds(child.get(), ids);
}

// Split a single source run at a visible text boundary. Keep its enclosing
// hyperlink, run properties and any non-text siblings on their original sides.
using BookmarkBoundary = std::pair<Node*, Node*>;
std::optional<BookmarkBoundary> BookmarkCut(Node* leaf, size_t within, size_t length) {
  Node* run = leaf->parent;
  if (!run || !run->Is(W, "r") || !run->parent) return {};
  Node* parent = run->parent;
  Node* props = run->First(W, "rPr");
  Node* first_right = leaf;
  std::unique_ptr<Node> suffix;
  if (within == length) {
    first_right = leaf->Next();
    if (!first_right) return BookmarkBoundary{parent, run->Next()};
  } else if (within == 0) {
    if (run->children.front().get() == leaf || (props && props->Next() == leaf))
      return BookmarkBoundary{parent, run};
  } else {
    if (!leaf->Is(W, "t")) return {};
    const auto text = base::UTF8ToUTF16(leaf->Value());
    if (within >= text.size() || (text[within] >= 0xdc00 && text[within] <= 0xdfff)) return {};
    suffix = leaf->Clone(false);
    const auto value = std::u16string_view(text);
    suffix->SetText(base::UTF16ToUTF8(value.substr(within)), true);
    leaf->SetText(base::UTF16ToUTF8(value.substr(0, within)), true);
    first_right = leaf->Next();
  }
  auto right = run->Clone(false);
  if (props) right->Insert(props->Clone());
  if (suffix) right->Insert(std::move(suffix));
  while (first_right) {
    Node* next = first_right->Next();
    if (first_right != props) right->Insert(run->Take(first_right));
    first_right = next;
  }
  return BookmarkBoundary{parent, parent->Insert(std::move(right), run->Next())};
}

// Keep the optional Office 2016/2018 identifiers in step with an existing modern thread.
bool AddReplyIdentity(Model& model, const std::string& paragraph, const std::string& date) {
  Node* identities = nullptr;
  Node* extensible = nullptr;
  for (const auto& [id, link] : model.links) {
    if (link.external) continue;
    if (link.type == "http://schemas.microsoft.com/office/2016/09/relationships/commentsIds") {
      identities = model.package->Part(link.target);
      if (!identities || identities->Local() != "commentsIds" ||
          identities->uri != "http://schemas.microsoft.com/office/word/2016/wordml/cid") return false;
    } else if (link.type == "http://schemas.microsoft.com/office/2018/08/relationships/commentsExtensible") {
      extensible = model.package->Part(link.target);
      if (!extensible || extensible->Local() != "commentsExtensible" ||
          extensible->uri != "http://schemas.microsoft.com/office/word/2018/wordml/cex") return false;
    } else continue;
    model.modified.insert(link.target);
  }
  if (!identities) return !extensible;
  std::set<std::string> used;
  for (Node* part : {identities, extensible}) {
    if (!part) continue;
    for (const auto& record : part->children)
      used.insert(base::ToUpperASCII(ExtensionAttribute(record.get(), part->uri, "durableId")));
  }
  unsigned sequence = 0;
  std::string durable;
  do { durable = base::StringPrintf("%08X", ++sequence); } while (used.contains(durable));
  auto append = [&](Node* part, const char* local, const char* attr, const std::string& value) {
    auto* record = part->Add(local);
    record->SetAttr("xmlns:crId", part->uri, "http://www.w3.org/2000/xmlns/");
    record->SetAttr("crId:durableId", durable, part->uri);
    record->SetAttr(std::string("crId:") + attr, value, part->uri);
  };
  append(identities, "commentId", "paraId", paragraph);
  if (extensible) append(extensible, "commentExtensible", "dateUtc", date);
  return true;
}

bool AddWordCommentReply(Model& model, Node* document, Node* parent_paragraph, std::string& extension_path,
                         const DocumentEdits::CommentReply& reply) {
  if (!parent_paragraph || base::TrimWhitespace(reply.text, base::TRIM_ALL).empty()) return false;
  const auto* link = Related(model.links, "comments");
  if (!link) return false;
  auto* comments = model.package->Part(link->target);
  if (!comments) return false;
  const std::string w15 = "http://schemas.microsoft.com/office/word/2012/wordml";
  const std::string xmlns = "http://www.w3.org/2000/xmlns/";
  if (extension_path.empty()) {
    const auto dir = model.package->main.substr(0, model.package->main.rfind('/') + 1);
    extension_path = dir + "commentsExtended.xml";
    for (int n = 1; !model.package->FindPart(extension_path).empty(); ++n)
      extension_path = dir + "commentsExtended" + base::NumberToString(n) + ".xml";
    if (!model.package->AddPart(extension_path, "<w15:commentsEx xmlns:w15=\"" + w15 + "\"/>",
                                "application/vnd.openxmlformats-officedocument.wordprocessingml.commentsExtended+xml") ||
        EnsureWordRelationship(model, document, "commentsExtended", extension_path, nullptr,
                               "http://schemas.microsoft.com/office/2011/relationships/commentsExtended").empty()) return false;
    model.modified.insert("[Content_Types].xml");
  }
  Node* extension = model.package->Part(extension_path);
  if (!extension || extension->uri != w15 || extension->Local() != "commentsEx") return false;

  // Word anchors the reply at the same text as its parent. Also handle a point
  // comment whose only marker in the main story is a reference.
  Node* start = nullptr;
  Node* end = nullptr;
  Node* reference = nullptr;
  std::set<int> ids;
  CollectIds(comments, ids);
  auto markers = [&](auto& visit, Node* node) -> void {
    if (node->Is(W, "commentRangeStart") || node->Is(W, "commentRangeEnd") || node->Is(W, "commentReference")) {
      auto id = Val(node, "id");
      int n;
      if (base::StringToInt(id, &n)) ids.insert(n);
      if (id == reply.parent_id) {
        if (node->Is(W, "commentRangeStart")) start = node;
        else if (node->Is(W, "commentRangeEnd")) end = node;
        else reference = node;
      }
    }
    if (IsAlternate(*node)) {
      if (auto* branch = SelectBranch(*node)) visit(visit, branch);
    } else for (const auto& child : node->children) visit(visit, child.get());
  };
  markers(markers, document);
  std::string anchor_part = model.package->main;
  if (!reference && !start && !end) {
    for (const auto& [key, story_link] : model.links) {
      if (!story_link.Is("header") && !story_link.Is("footer") && !story_link.Is("footnotes") && !story_link.Is("endnotes")) continue;
      auto* story = model.package->Part(story_link.target);
      if (!story) return false;
      markers(markers, story);
      if (reference || start || end) {
        anchor_part = story_link.target;
        break;
      }
    }
    if (!reference && !start && !end) return false;
  }
  int id = 0;
  while (ids.contains(id)) ++id;
  const auto new_id = base::NumberToString(id);
  if (start) SetWordAttribute(start->parent->Add("commentRangeStart", start->Next()), "id", new_id);
  if (end) SetWordAttribute(end->parent->Add("commentRangeEnd", end), "id", new_id);
  Node* at = end ? end : start;
  Node* ref;
  if (reference) {
    auto* run = reference->parent.get();
    // A reference-only run can be copied verbatim, including its character style.
    if (run->Is(W, "r") && run->parent && std::ranges::all_of(run->children, [&](const auto& child) {
          return child.get() == reference || child->Is(W, "rPr");
        })) {
      auto* copy = run->parent->Insert(run->Clone(), run);
      ref = copy->First(W, "commentReference");
    } else ref = run->Add("commentReference", reference);
  } else ref = at->parent->Add("r", at->Next())->Add("commentReference");
  SetWordAttribute(ref, "id", new_id);

  std::set<std::string> para_ids;
  auto collect = [&](auto& visit, Node* node) -> void {
    if (node->Is(W, "p")) para_ids.insert(base::ToUpperASCII(ExtensionAttribute(node, kWord14, "paraId")));
    for (const auto& child : node->children) visit(visit, child.get());
  };
  collect(collect, comments);
  for (const auto& record : extension->children)
    para_ids.insert(base::ToUpperASCII(ExtensionAttribute(record.get(), w15, "paraId")));
  unsigned next_para = 1;
  auto paragraph_id = [&](Node* paragraph) {
    auto value = ExtensionAttribute(paragraph, kWord14, "paraId");
    if (!value.empty()) return base::ToUpperASCII(value);
    do { value = base::StringPrintf("%08X", next_para++); } while (!para_ids.insert(value).second);
    const std::string mc = "http://schemas.openxmlformats.org/markup-compatibility/2006";
    auto ignored = ExtensionAttribute(paragraph, mc, "Ignorable");
    if (!ignored.empty()) ignored += ' ';
    paragraph->SetAttr("xmlns:crMc", mc, xmlns);
    paragraph->SetAttr("xmlns:crWord14", std::string(kWord14), xmlns);
    paragraph->SetAttr("crMc:Ignorable", ignored + "crWord14", mc);
    paragraph->SetAttr("crWord14:paraId", value, std::string(kWord14));
    return value;
  };
  const auto parent_id = paragraph_id(parent_paragraph);
  auto* item = comments->Add("comment");
  SetWordAttribute(item, "id", new_id);
  SetWordAttribute(item, "author", base::UTF16ToUTF8(reply.author));
  const auto date = base::TimeFormatAsIso8601(base::Time::Now());
  SetWordAttribute(item, "date", date);
  Node* last = nullptr;
  for (auto line : base::SplitStringPiece(reply.text, u"\n", base::KEEP_WHITESPACE, base::SPLIT_WANT_ALL)) {
    last = item->Add("p");
    last->Add("r")->Add("t")->SetText(base::UTF16ToUTF8(line), true);
  }
  const auto child_id = paragraph_id(last);
  auto* record = extension->Add("commentEx");
  record->SetAttr("xmlns:crw15", w15, xmlns);
  record->SetAttr("crw15:paraId", child_id, w15);
  record->SetAttr("crw15:paraIdParent", parent_id, w15);
  model.modified.insert(anchor_part);
  model.modified.insert(link->target);
  model.modified.insert(extension_path);
  return AddReplyIdentity(model, child_id, date);
}

// Keep the last paragraph identity: modern replies and resolution records refer to it.
void ReplaceCommentBody(Node* comment, Node* last, std::u16string_view text) {
  auto tail = last ? last->Clone(false) : nullptr;
  if (tail) {
    for (auto* parent = last->parent.get(); parent && parent != comment; parent = parent->parent) InheritWordNamespaces(*tail, *parent);
    if (auto* properties = last->First(W, "pPr")) tail->Insert(properties->Clone());
  }
  std::unique_ptr<Node> reference;
  for (auto* paragraph : comment->All(W, "p")) {
    for (auto* run : paragraph->All(W, "r")) {
      if (auto* mark = run->First(W, "annotationRef")) {
        reference = run->Clone(false);
        for (auto* parent = run->parent.get(); parent && parent != comment; parent = parent->parent) InheritWordNamespaces(*reference, *parent);
        if (auto* properties = run->First(W, "rPr")) reference->Insert(properties->Clone());
        reference->Insert(mark->Clone());
        break;
      }
    }
    if (reference) break;
  }
  comment->children.clear();
  auto lines = base::SplitStringPiece(text, u"\n", base::KEEP_WHITESPACE, base::SPLIT_WANT_ALL);
  for (size_t i = 0; i < lines.size(); ++i) {
    auto* paragraph = i + 1 == lines.size() && tail ? comment->Insert(std::move(tail)) : comment->Add("p");
    if (reference) paragraph->Insert(std::move(reference));
    paragraph->Add("r")->Add("t")->SetText(base::UTF16ToUTF8(lines[i]), true);
  }
}

void FormatCommentBody(Node* node, const WordThreadEdit& edit) {
  if (node->Is(W, "del") || node->Is(W, "moveFrom")) return;
  if (!node->Is(W, "r")) {
    for (const auto& child : node->children) FormatCommentBody(child.get(), edit);
    return;
  }
  auto* props = node->First(W, "rPr");
  if (!props) props = node->Add("rPr", node->children.empty() ? nullptr : node->children.front().get());
  if (edit.bold) {
    SetFlag(props, "b", *edit.bold);
    SetFlag(props, "bCs", *edit.bold);
  }
  if (edit.rgb) {
    auto* color = Property(props, "color", " spacing w kern position sz szCs highlight u effect bdr shd fitText vertAlign rtl cs em lang eastAsianLayout specVanish oMath rPrChange ");
    RemoveAttributes(color, {"themeColor", "themeTint", "themeShade"});
    SetWordValue(color, base::StringPrintf("%06X", *edit.rgb));
    if (auto* fill = Word14Child(props, "textFill")) props->Take(fill);
  }
}

bool RemoveCommentMarkers(Node* parent, const std::set<std::string>& ids) {
  bool changed = false;
  std::erase_if(parent->children, [&](const auto& child) {
    const bool marker = child->Is(W, "commentRangeStart") || child->Is(W, "commentRangeEnd") || child->Is(W, "commentReference");
    if (marker && ids.contains(Val(child.get(), "id"))) {
      changed = true;
      return true;
    }
    if (!RemoveCommentMarkers(child.get(), ids)) return false;
    changed = true;
    return child->Is(W, "r") && std::ranges::all_of(child->children, [](const auto& entry) {
      return entry->Is(W, "rPr") || (entry->name.empty() && base::TrimWhitespaceASCII(entry->text, base::TRIM_ALL).empty());
    });
  });
  return changed;
}

bool RemoveCommentRecords(Model& model, Node* document, Node* comments, const std::set<std::string>& ids,
                          const std::set<std::string>& paragraphs) {
  if (RemoveCommentMarkers(document, ids)) model.modified.insert(model.package->main);
  std::set<std::string> durable_ids;
  Node* extensible = nullptr;
  std::string extensible_path;
  for (const auto& [key, link] : model.links) {
    if (link.external) continue;
    if (link.Is("header") || link.Is("footer") || link.Is("footnotes") || link.Is("endnotes")) {
      auto* story = model.package->Part(link.target);
      if (!story) return false;
      if (RemoveCommentMarkers(story, ids)) model.modified.insert(link.target);
      continue;
    }
    const bool identity = link.type == "http://schemas.microsoft.com/office/2016/09/relationships/commentsIds";
    const bool extended = link.type == "http://schemas.microsoft.com/office/2011/relationships/commentsExtended";
    if (link.type == "http://schemas.microsoft.com/office/2018/08/relationships/commentsExtensible") {
      extensible = model.package->Part(link.target);
      if (!extensible || extensible->Local() != "commentsExtensible") return false;
      extensible_path = link.target;
    }
    if (!extended && !identity) continue;
    auto* part = model.package->Part(link.target);
    if (!part || part->Local() != (identity ? "commentsIds" : "commentsEx")) return false;
    if (std::erase_if(part->children, [&](const auto& record) {
          if (record->uri != part->uri || record->Local() != (identity ? "commentId" : "commentEx") ||
              !paragraphs.contains(base::ToUpperASCII(ExtensionAttribute(record.get(), part->uri, "paraId")))) return false;
          if (identity) durable_ids.insert(base::ToUpperASCII(ExtensionAttribute(record.get(), part->uri, "durableId")));
          return true;
        })) model.modified.insert(link.target);
  }
  durable_ids.erase("");
  if (extensible && std::erase_if(extensible->children, [&](const auto& record) {
        return record->uri == extensible->uri && record->Local() == "commentExtensible" &&
            durable_ids.contains(base::ToUpperASCII(ExtensionAttribute(record.get(), extensible->uri, "durableId")));
      })) model.modified.insert(extensible_path);
  size_t removed = 0;
  auto erase_comments = [&](auto& visit, Node* parent) -> void {
    removed += std::erase_if(parent->children, [&](const auto& item) {
      if (item->process_content) visit(visit, item.get());
      return item->Is(W, "comment") && ids.contains(Val(item.get(), "id"));
    });
  };
  erase_comments(erase_comments, comments);
  return removed == ids.size();
}

bool ApplyWordThreadEdits(Model& model, Node* document, std::string& extension_path,
                          const std::map<std::string, WordThreadEdit>& edits, const WordTheme& theme) {
  const auto* link = Related(model.links, "comments");
  auto* comments = link ? model.package->Part(link->target) : nullptr;
  if (!comments || !comments->Is(W, "comments")) return false;
  std::map<std::string, Node*> nodes;
  for (auto* node : comments->All(W, "comment"))
    if (!nodes.emplace(Val(node, "id"), node).second) return false;
  std::set<std::string> deleted, paragraphs;
  for (const auto& [id, edit] : edits) {
    auto found = model.doc->word_comments.find(id);
    if (found == model.doc->word_comments.end() || !nodes.contains(id)) return false;
    const auto& thread = *found->second;
    if (!edit.remove && !edit.deleted_replies.empty()) {
      // A reply may disappear only with all of its descendants.
      size_t deleting_depth = SIZE_MAX;
      size_t matched = 0;
      for (const auto& item : thread) {
        if (item.depth <= deleting_depth) deleting_depth = SIZE_MAX;
        if (item.depth && edit.deleted_replies.contains(item.comment_id)) {
          deleting_depth = std::min(deleting_depth, item.depth);
          ++matched;
        } else if (item.depth > deleting_depth) return false;
      }
      if (matched != edit.deleted_replies.size()) return false;
    }
    for (const auto& item : thread) {
      if (!edit.remove && !edit.deleted_replies.contains(item.comment_id)) continue;
      deleted.insert(item.comment_id);
      if (!item.paragraph_id.empty()) paragraphs.insert(item.paragraph_id);
    }
    if (edit.remove) continue;
    if (!edit.replies.empty() && !thread.front().can_reply) return false;
    size_t rewritten = 0;
    for (const auto& reply : thread) {
      auto text = edit.reply_texts.find(reply.comment_id);
      if (text == edit.reply_texts.end()) continue;
      if (!reply.depth || deleted.contains(reply.comment_id) || !nodes.contains(reply.comment_id)) return false;
      auto* target = nodes.at(reply.comment_id);
      Node* tail = nullptr;
      WordComment original;
      bool first = true;
      ReadCommentBody(target, original, tail, first, theme);
      if (original.text != text->second) ReplaceCommentBody(target, tail, text->second);
      ++rewritten;
    }
    if (rewritten != edit.reply_texts.size()) return false;
    auto* node = nodes.at(id);
    Node* last = nullptr;
    if (edit.text || !edit.replies.empty()) {
      WordComment original;
      bool first = true;
      ReadCommentBody(node, original, last, first, theme);
      for (const auto& [serial, reply] : edit.replies) {
        if (!last || !AddWordCommentReply(model, document, last, extension_path, {id, reply.text, reply.author}))
          return false;
      }
      if (edit.text) ReplaceCommentBody(node, last, *edit.text);
    }
    if (edit.bold || edit.rgb) FormatCommentBody(node, edit);
  }
  model.modified.insert(link->target);
  return deleted.empty() || RemoveCommentRecords(model, document, comments, deleted, paragraphs);
}

bool AddWordRangeMarkers(Model& model, Node* root, const DocumentEdits& edits, std::string& extension_path) {
  struct Mark { int id; std::string name; bool comment = false; bool end = false; };
  using Cuts = std::map<size_t, std::vector<Mark>, std::greater<>>;
  std::map<size_t, Cuts> paragraphs;
  std::set<int> ids;
  CollectIds(root, ids);
  std::set<std::u16string> names;
  for (const auto& entry : model.doc->bookmarks) names.insert(StyleKey(entry.first));
  int id = 0;
  Node* comments = nullptr;
  if (!edits.added_comments.empty()) {
    std::string path;
    if (auto* relation = Related(model.links, "comments")) {
      path = relation->target;
    } else {
      const auto dir = model.package->main.substr(0, model.package->main.rfind('/') + 1);
      path = dir + "comments.xml";
      for (int n = 1; !model.package->FindPart(path).empty(); ++n)
        path = dir + "comments" + base::NumberToString(n) + ".xml";
      if (!model.package->AddPart(path, "<w:comments xmlns:w=\"" + root->uri + "\"/>",
                                  "application/vnd.openxmlformats-officedocument.wordprocessingml.comments+xml") ||
          EnsureWordRelationship(model, root, "comments", path).empty()) return false;
      model.modified.insert("[Content_Types].xml");
    }
    comments = model.package->Part(path);
    if (!comments || !comments->Is(W, "comments")) return false;
    CollectIds(comments, ids);
    model.modified.insert(path);
  }
  struct PendingReplies {
    raw_ptr<const WordCommentEdit> item;
    std::string id;
    raw_ptr<Node> paragraph;
  };
  std::vector<PendingReplies> replies;
  for (const auto& item : edits.added_comments) {
    const auto& edit = item.anchor;
    if (edit.paragraph >= model.bindings.size() || item.text.empty() ||
        !model.doc->blocks[edit.paragraph].IsWordCommentParagraph() || model.bindings[edit.paragraph].part != model.package->main)
      return false;
    while (ids.contains(id)) {
      if (id == INT_MAX) return false;
      ++id;
    }
    ids.insert(id);
    auto* comment = comments->Add("comment");
    SetWordAttribute(comment, "id", base::NumberToString(id));
    SetWordAttribute(comment, "author", base::UTF16ToUTF8(item.author));
    Node* last = nullptr;
    for (auto line : base::SplitStringPiece(item.text, u"\n", base::KEEP_WHITESPACE, base::SPLIT_WANT_ALL)) {
      last = comment->Add("p");
      auto* span = last->Add("r");
      if (item.bold || item.rgb) {
        auto* props = span->Add("rPr");
        if (item.bold) {
          for (const char* tag : {"b", "bCs"}) SetWordAttribute(props->Add(tag), "val", *item.bold ? "1" : "0");
        }
        if (item.rgb) SetWordAttribute(props->Add("color"), "val", base::StringPrintf("%06X", *item.rgb));
      }
      span->Add("t")->SetText(base::UTF16ToUTF8(line), true);
    }
    if (!item.replies.empty()) replies.push_back({&item, base::NumberToString(id), last});
    auto& cuts = paragraphs[edit.paragraph];
    cuts[edit.range.start()].push_back({id, {}, true});
    cuts[edit.range.end()].push_back({id, {}, true, true});
  }
  for (const auto& [name, edit] : edits.added_bookmarks) {
    if (name.empty() || !names.insert(StyleKey(name)).second || edit.paragraph >= model.bindings.size() ||
        !model.doc->blocks[edit.paragraph].body_paragraph) return false;
    while (ids.contains(id)) {
      if (id == INT_MAX) return false;
      ++id;
    }
    ids.insert(id);
    auto& cuts = paragraphs[edit.paragraph];
    cuts[edit.range.start()].push_back({id, name});
    cuts[edit.range.end()].push_back({id, {}, false, true});
  }
  for (const auto& [index, cuts] : paragraphs) {
    const auto& block = model.doc->blocks[index];
    const auto& binding = model.bindings[index];
    Node* paragraph = binding.container;
    if (!block.editable || block.permission_range || !binding.joined_paragraphs.empty() ||
        !paragraph || !paragraph->Is(W, "p") || model.doc->track_revisions) return false;
    std::vector<size_t> ends;
    size_t length = 0;
    for (const auto& run : block.runs) {
      length += run.text.size();
      ends.push_back(length);
    }
    // Work backwards so each original leaf remains the prefix of later splits.
    for (const auto& [position, marks] : cuts) {
      if (position > length) return false;
      BookmarkBoundary boundary{paragraph, nullptr};
      if (length) {
        auto iter = position == length ? std::ranges::lower_bound(ends, length) : std::ranges::upper_bound(ends, position);
        const size_t i = iter - ends.begin();
        if (i >= binding.leaves.size()) return false;
        const size_t start = i ? ends[i - 1] : 0;
        auto cut = BookmarkCut(binding.leaves[i], position - start, ends[i] - start);
        if (!cut) return false;
        boundary = *cut;
      }
      for (const auto& mark : marks) {
        const char* tag = mark.comment ? (mark.end ? "commentRangeEnd" : "commentRangeStart") :
                                         (mark.end ? "bookmarkEnd" : "bookmarkStart");
        auto* node = boundary.first->Add(tag, boundary.second);
        if (mark.comment && mark.end) {
          auto* reference = boundary.first->Add("r", boundary.second)->Add("commentReference");
          SetWordAttribute(reference, "id", base::NumberToString(mark.id));
        }
        SetWordAttribute(node, "id", base::NumberToString(mark.id));
        if (!mark.name.empty()) SetWordAttribute(node, "name", mark.name);
      }
    }
    model.modified.insert(binding.part);
  }
  // A reply needs both the saved root ID and the markers inserted above.
  for (const auto& pending : replies)
    for (const auto& reply : pending.item->replies)
      if (!AddWordCommentReply(model, root, pending.paragraph, extension_path, {pending.id, reply.text, reply.author})) return false;
  return true;
}

// Keep unchanged text outside revision wrappers. Compare UTF-16 only at scalar
// boundaries so accepting or rejecting a replacement cannot split a surrogate.
struct Replacement {
  size_t prefix = 0;
  size_t old_end;
  size_t new_end;
  Replacement(std::u16string_view old, std::u16string_view text)
      : old_end(old.size()), new_end(text.size()) {
    while (prefix < old_end && prefix < new_end && old[prefix] == text[prefix]) ++prefix;
    if (prefix < old_end && prefix && old[prefix] >= 0xdc00 && old[prefix] <= 0xdfff) --prefix;
    while (old_end > prefix && new_end > prefix && old[old_end - 1] == text[new_end - 1]) {
      --old_end;
      --new_end;
    }
    if (old_end < old.size() && old[old_end] >= 0xdc00 && old[old_end] <= 0xdfff) {
      ++old_end;
      ++new_end;
    }
  }
};

bool WriteTrackedLeaf(Model& model, Node* paragraph, Node* leaf, const Run& original, base::span<const Run> runs,
                      const Block& block, std::string& style,
                      std::vector<std::pair<Node*, std::string>>& breaks) {
  Node* source = leaf->parent;
  Node* container = source->parent;
  Node* props = source->First(W, "rPr");
  std::u16string text;
  for (const auto& run : runs) text += run.text;
  const Replacement diff(original.text, text);
  const bool symbol = leaf->Is(W, "sym");
  auto retains_symbol = [&](const Run& run) {
    return !run.symbol_font.empty() && run.text == original.text;
  };
  const bool removed = symbol ? !std::ranges::any_of(runs, retains_symbol) : diff.prefix != diff.old_end;
  bool deleted = false;
  auto deletion = [&] {
    if (deleted || !removed) return;
    deleted = true;
    auto* change = container->Add("del", source);
    model.StampRevision(change);
    auto* run = change->Insert(source->Clone(false));
    if (props) run->Insert(props->Clone());
    if (leaf->Is(W, "t"))
      run->Add("delText")->SetText(base::UTF16ToUTF8(std::u16string_view(original.text).substr(diff.prefix, diff.old_end - diff.prefix)), true);
    else run->Insert(leaf->Clone());
  };
  size_t offset = 0;
  for (const auto& run : runs) {
    if (run.split_style) {
      Node* marker = container->Insert(source->Clone(false), source)->Add("br");
      breaks.emplace_back(marker, *run.split_style);
      if (!run.split_style->empty()) style = *run.split_style;
      continue;
    }
    const size_t end = offset + run.text.size();
    size_t local = 0;
    while (offset < end) {
      const bool insertion = symbol ? !retains_symbol(run) : offset >= diff.prefix && offset < diff.new_end;
      const size_t stop = symbol ? end : offset < diff.prefix ? std::min(end, diff.prefix) :
                          insertion ? std::min(end, diff.new_end) : end;
      if (symbol || offset >= diff.prefix) deletion();
      Node* owner = container;
      if (insertion) {
        owner = container->Add("ins", source);
        model.StampRevision(owner);
      }
      Node* span = owner->Insert(source->Clone(false), insertion ? nullptr : source);
      const Run* inherited = &original;
      Node* direct = props;
      if (run.properties == Run::Properties::kMark) {
        direct = First(paragraph->First(W, "pPr"), W, "rPr");
        inherited = &block.mark;
      } else if (run.properties == Run::Properties::kParagraphStyle) {
        direct = nullptr;
        auto it = model.doc->paragraph_styles.find(style);
        inherited = it == model.doc->paragraph_styles.end() ? &block.mark : &it->second.mark;
      }
      const bool changed = ChangedFormatting(run, *inherited);
      if (direct || changed) {
        auto* formatting = direct ? span->Insert(direct->Clone()) : span->Add("rPr");
        WriteRunFormatting(formatting, run, *inherited);
        if (changed && !insertion && model.doc->track_formatting) {
          auto* history = formatting->Add("rPrChange");
          model.StampRevision(history);
          if (props) history->Insert(props->Clone());
          else history->Add("rPr");
        }
      }
      auto part = std::u16string_view(run.text).substr(local, stop - offset);
      if (!insertion && !leaf->Is(W, "t") && part == original.text) span->Insert(leaf->Clone());
      else WriteText(span, nullptr, part);
      if (!WriteWordLink(model, span, run)) return false;
      local += stop - offset;
      offset = stop;
    }
  }
  deletion();
  return true;
}

void SetWordCellAlignment(Node* properties, Block::CellAlignment alignment) {
  auto* value = Property(properties, "vAlign", " hideMark headers cellIns cellDel cellMerge tcPrChange ");
  SetWordValue(value, alignment == Block::CellAlignment::kTop ? "top" :
                      alignment == Block::CellAlignment::kCenter ? "center" : "bottom");
}

bool WriteTable(Model& model, Node* before, Node* parent, const WordTableEdit& table, int width) {
  if (table.paragraphs.empty() || !parent->Is(W, "body")) return false;
  Node* tbl = parent->Add("tbl", before);
  Node* props = tbl->Add("tblPr");
  auto width_property = [](Node* node, std::string_view type, int value) {
    SetWordAttribute(node, "w", base::NumberToString(value));
    SetWordAttribute(node, "type", std::string(type));
  };
  width_property(props->Add("tblW"), "dxa", width);
  auto* borders = props->Add("tblBorders");
  for (auto side : {"top", "left", "bottom", "right", "insideH", "insideV"}) {
    auto* edge = borders->Add(side);
    SetWordValue(edge, "single");
    SetWordAttribute(edge, "sz", "6");
    SetWordAttribute(edge, "color", "808080");
  }
  SetWordAttribute(props->Add("tblLayout"), "type", "fixed");
  auto* margins = props->Add("tblCellMar");
  for (auto side : {std::string_view("top"), std::string_view("left"),
                    std::string_view("bottom"), std::string_view("right")})
    width_property(margins->Add(side), "dxa", side == "top" || side == "bottom" ? 30 : 60);
  auto* grid = tbl->Add("tblGrid");
  const int columns = table.paragraphs.front().grid_total;
  if (columns < 1 || columns > 63) return false;
  auto column_width = [=](int col) { return width * (col + 1) / columns - width * col / columns; };
  for (int col = 0; col < columns; ++col)
    SetWordAttribute(grid->Add("gridCol"), "w", base::NumberToString(column_width(col)));
  int row = -1, column = -1;
  Node* tr = nullptr;
  Node* tc = nullptr;
  for (const auto& block : table.paragraphs) {
    if (block.row != row) {
      if (block.row != row + 1 || (tr && column != columns - 1)) return false;
      row = block.row;
      column = -1;
      tr = tbl->Add("tr");
      if (model.doc->track_revisions) model.StampRevision(tr->Add("trPr")->Add("ins"));
    }
    if (column != block.column) {
      if (block.column != column + 1 || block.column >= columns || !tr) return false;
      column = block.column;
      tc = tr->Add("tc");
      auto* cell_props = tc->Add("tcPr");
      width_property(cell_props->Add("tcW"), "dxa", column_width(column));
      if (block.cell_fill) {
        auto* shading = cell_props->Add("shd");
        SetWordValue(shading, "clear");
        SetWordAttribute(shading, "fill", base::StringPrintf("%06X", block.cell_fill->background));
      }
      if (block.edited_cell_alignment) SetWordCellAlignment(cell_props, *block.edited_cell_alignment);
    }
    if (!tc) return false;
    Node* p = tc->Add("p");
    if (!block.style.empty()) SetWordValue(p->Add("pPr")->Add("pStyle"), block.style);
    WriteParagraphProperties(p, {block.alignment, block.paragraph_patch, block.bidi, block.cell_mark_format});
    for (const Run& run : block.runs) {
      if (run.text.empty()) continue;
      std::string utf8;
      if (!base::UTF16ToUTF8(run.text.data(), run.text.size(), &utf8) ||
          std::ranges::any_of(run.text, [](char16_t c) {
            return (c < 32 && c != 9 && c != 10 && c != 13) || c == 0xfffe || c == 0xffff;
          })) return false;
      auto* r = p->Add("r");
      WriteRunFormatting(r->Add("rPr"), run, block.cell_mark_format ? block.cell_mark_format->inherited : block.mark);
      WriteText(r, nullptr, run.text);
      if (!WriteWordLink(model, r, run)) return false;
    }
  }
  return column == columns - 1;
}

void SetTableWidth(Node* property, int twips) {
  SetWordAttribute(property, "type", "dxa");
  SetWordAttribute(property, "w", base::NumberToString(twips));
}

Node* RowProperties(Node* row) {
  return Property(row, "trPr", " tc sdt customXml ");
}

void RepeatTableRow(Node* row, bool repeat) {
  SetWordValue(Property(RowProperties(row), "tblHeader",
      " tblCellSpacing jc hidden ins del trPrChange "), repeat ? "1" : "0");
}

std::unique_ptr<Node> CloneTableProperty(Node* property) {
  auto copy = property->Clone();
  for (auto* parent = property->parent.get(); parent && !parent->Is(W, "tbl"); parent = parent->parent)
    InheritWordNamespaces(*copy, *parent);
  return copy;
}

Node* AppendWordCell(Model& model, Node* row, Node* donor, const Block& block, int width) {
  Node* cell = row->Add("tc");
  auto* props = cell->Add("tcPr");
  auto* old = First(donor, W, "tcPr");
  if (width > 0) SetTableWidth(props->Add("tcW"), width);
  // Only presentation properties are inherited. Merge state, revision IDs,
  // bookmarks, fields and drawings belong to the original cell.
  for (auto tag : {"tcBorders", "shd", "noWrap", "tcMar", "textDirection", "tcFitText", "vAlign", "hideMark"}) {
    if (auto* value = First(old, W, tag)) props->Insert(CloneTableProperty(value));
  }
  if (block.edited_cell_alignment) SetWordCellAlignment(props, *block.edited_cell_alignment);
  if (block.edited_cell_fill) {
    if (auto* shading = props->First(W, "shd")) props->Take(shading);
    auto* shading = Property(props, "shd", " noWrap tcMar textDirection tcFitText vAlign hideMark ");
    SetWordValue(shading, "clear");
    SetWordAttribute(shading, "fill", base::StringPrintf("%06X", *block.edited_cell_fill));
  }
  auto* paragraph = cell->Add("p");
  auto* source = First(First(donor, W, "p"), W, "pPr");
  if (source) {
    auto copy = CloneTableProperty(source);
    if (auto* mark = copy->First(W, "rPr")) {
      std::erase_if(mark->children, [](const auto& child) {
        return child->Is(W, "ins") || child->Is(W, "del") || child->Is(W, "moveFrom") ||
               child->Is(W, "moveTo") || child->Is(W, "rPrChange");
      });
    }
    std::erase_if(copy->children, [](const auto& property) {
      return property->Is(W, "pPrChange") || property->Is(W, "sectPr") || property->Is(W, "numPr") ||
             property->Is(W, "cnfStyle") || property->Is(W, "framePr");
    });
    paragraph->Insert(std::move(copy));
  }
  WriteParagraphProperties(paragraph, {block.alignment, block.paragraph_patch, block.bidi, block.cell_mark_format},
                           nullptr, block.style.empty() ? nullptr : &block.style);
  for (const auto& run : block.runs) {
    if (run.text.empty()) continue;
    auto* child = paragraph->Add("r");
    auto* inherited = First(paragraph->First(W, "pPr"), W, "rPr");
    auto* formatting = inherited ? child->Insert(inherited->Clone()) : child->Add("rPr");
    WriteRunFormatting(formatting, run, block.mark);
    WriteText(child, nullptr, run.text);
    if (!WriteWordLink(model, child, run)) return nullptr;
  }
  return cell;
}

// Keep the existing width and first label column. Scale the remaining tracks
// proportionally, using the last track as the weight of the appended column.
bool ExtendWordGrid(Node* table, std::vector<int>& widths, int position, int donor) {
  auto* grid = Property(table, "tblGrid", " tr sdt customXml ");
  if (!InsertWordGridTrack(widths, position, donor)) return false;
  auto tracks = grid->All(W, "gridCol");
  for (size_t i = 0; i < widths.size(); ++i) {
    auto* track = i < tracks.size() ? tracks[i] : grid->Add("gridCol", grid->First(W, "tblGridChange"));
    SetWordAttribute(track, "w", base::NumberToString(widths[i]));
  }
  return true;
}

bool HasWordRangeMarker(const Node& node) {
  if (Namespace(node.uri) == W) {
    const auto tag = node.Local();
    if (tag.starts_with("bookmark") || tag.starts_with("commentRange") || tag.ends_with("RangeStart") ||
        tag.ends_with("RangeEnd") || tag == "permStart" || tag == "permEnd" || tag == "fldChar" ||
        tag == "sectPr" || tag == "ins" || tag == "del" || tag == "sdt") return true;
  }
  return std::ranges::any_of(node.children, [](const auto& child) { return HasWordRangeMarker(*child); });
}

bool DeleteWordTableTrack(Model& model, Node* table, const std::vector<Node*>& rows, const WordTableResize& edit) {
  const bool column = edit.kind == WordTableResize::Kind::kDeleteColumn;
  const int extent = column ? edit.columns : edit.rows;
  const int at = edit.delete_index;
  if (at < 0 || at >= extent || extent <= 1) return false;
  auto* grid = table->First(W, "tblGrid");
  if (First(grid, W, "tblGridChange")) return false;
  auto tracks = grid ? grid->All(W, "gridCol") : std::vector<Node*>{};
  if (tracks.size() > size_t(edit.columns)) return false;
  const int width = column && size_t(at) < tracks.size() ? TwipUnits(Val(tracks[at], "w"), 1, 0, 0, 65535) : 0;
  auto shrink = [&](Node* property) {
    if (property && width && Val(property, "type") == "dxa") {
      const int old = TwipUnits(Val(property, "w"), 1, 0, 0, 65535);
      SetTableWidth(property, std::max(0, old - width));
    }
  };
  auto detach = [&](Node* node) { model.removed_word_nodes.push_back(node->parent->Take(node)); };
  std::map<int, std::pair<int, Node*>> above;
  for (int r = column ? 0 : at; r < (column ? edit.rows : std::min(edit.rows, at + 2)); ++r) {
    Node* row = rows[r];
    auto* props = row->First(W, "trPr");
    auto* before = First(props, W, "gridBefore");
    auto* after = First(props, W, "gridAfter");
    const int skip = Units(Val(before), 1, 0, 0, 65535);
    int pos = skip;
    auto cells = WordRowCells(row);
    if (cells.empty() || cells.size() != row->All(W, "tc").size()) return false;
    for (auto* cell : cells) {
      auto* tc = cell->First(W, "tcPr");
      auto* span_node = First(tc, W, "gridSpan");
      const int span = Units(Val(span_node), 1, 1, 1, 65535);
      if (cell->parent != row || pos + span > edit.columns || First(tc, W, "tcPrChange") ||
          First(tc, W, "cellDel") || First(tc, W, "cellIns") || First(tc, W, "cellMerge") || First(tc, W, "hMerge")) return false;
      if (column && pos <= at && at < pos + span) {
        if (span > 1) {
          SetWordValue(span_node, base::NumberToString(span - 1));
          shrink(First(tc, W, "tcW"));
        } else {
          if (cells.size() == 1 || HasWordRangeMarker(*cell)) return false;
          detach(cell);
        }
      } else if (!column) {
        auto* merge = First(tc, W, "vMerge");
        if (r == at && merge) above.emplace(pos, std::pair(span, cell));
        if (r != at && merge && Val(merge) != "restart") {
          auto found = above.find(pos);
          if (found == above.end() || found->second.first != span) return false;
          Node* previous = found->second.second;
          if (Val(First(previous->First(W, "tcPr"), W, "vMerge")) == "restart") {
            // Only replace a continuation containing the usual empty paragraphs.
            // Some producers store real content in covered cells.
            if (std::ranges::any_of(cell->children, [](const auto& child) {
              if (child->name.empty() || child->Is(W, "tcPr")) return false;
              return !child->Is(W, "p") || std::ranges::any_of(child->children, [](const auto& item) {
                return !item->name.empty() && !item->Is(W, "pPr");
              });
            }) || HasWordRangeMarker(*cell)) return false;
            // Carry the anchor and its contents into the surviving row.
            InheritWordNamespaces(*previous, *rows[at]);
            row->Insert(rows[at]->Take(previous), cell);
            detach(cell);
          }
        }
      }
      pos += span;
    }
    if (column && at < skip) {
      SetWordValue(before, base::NumberToString(skip - 1));
      shrink(First(props, W, "wBefore"));
    } else if (column && at >= pos && after) {
      const int count = Units(Val(after), 1, 0, 0, 65535);
      if (at < pos + count) {
        SetWordValue(after, base::NumberToString(count - 1));
        shrink(First(props, W, "wAfter"));
      }
    }
  }
  if (column) {
    if (size_t(at) < tracks.size()) detach(tracks[at]);
    shrink(First(table->First(W, "tblPr"), W, "tblW"));
  } else {
    if (HasWordRangeMarker(*rows[at])) return false;
    detach(rows[at]);
  }
  model.modified.insert(model.package->main);
  return true;
}

// Rebuild only the covered tracks. Retain detached nodes while package bindings exist.
bool EditWordMerge(Model& model, Node* table, const std::vector<Node*>& rows, const WordTableResize& edit) {
  const auto& area = edit.cell_rect;
  if (area.IsEmpty() || !gfx::Rect(edit.columns, edit.rows).Contains(area)) return false;
  const bool split = edit.kind == WordTableResize::Kind::kUnmerge;
  if (split && edit.cells.size() != size_t(area.width() * area.height() - 1)) return false;
  bool already_merged = true;
  std::vector<std::vector<Node*>> bands(area.height());
  for (int y = area.y(); y < std::min(edit.rows, area.bottom() + 1); ++y) {
    auto* row = rows[y];
    int x = Units(Val(First(row->First(W, "trPr"), W, "gridBefore")), 1, 0, 0, 65535);
    int covered = 0;
    for (auto* cell : WordRowCells(row)) {
      auto* props = cell->First(W, "tcPr");
      const int width = Units(Val(First(props, W, "gridSpan")), 1, 1, 1, 65535);
      auto* vertical = First(props, W, "vMerge");
      const bool continues = vertical && Val(vertical) != "restart";
      if (x < area.right() && x + width > area.x()) {
        if (y == area.bottom()) {
          if (continues) return false;
        } else {
          if (cell->parent != row || x < area.x() || x + width > area.right() || First(props, W, "hMerge") ||
              First(props, W, "tcPrChange") || First(props, W, "cellMerge") || First(props, W, "cellIns") ||
              First(props, W, "cellDel") || (y == area.y() && continues)) return false;
          already_merged &= width == area.width() &&
              (y == area.y() ? area.height() == 1 || vertical : continues);
          bands[y - area.y()].push_back(cell);
          covered += width;
        }
      }
      x += width;
    }
    if (y < area.bottom() && covered != area.width()) return false;
  }
  if (!split && already_merged) return true;
  if (split && !already_merged) return false;
  auto has_content = [](const Node* cell) {
    return std::ranges::any_of(cell->children, [](const auto& child) {
      return !child->name.empty() && !child->Is(W, "tcPr") &&
          (!child->Is(W, "p") || std::ranges::any_of(child->children, [](const auto& item) {
            return !item->name.empty() && !item->Is(W, "pPr");
          }));
    });
  };
  if (split) {
    for (size_t r = 1; r < bands.size(); ++r)
      if (has_content(bands[r].front())) return false;
  }
  auto* grid = table->First(W, "tblGrid");
  const auto tracks = grid ? grid->All(W, "gridCol") : std::vector<Node*>();
  auto grid_width = [&](int first, int count) {
    if (first + count > static_cast<int>(tracks.size())) return 0;
    int sum = 0;
    for (int i = first; i < first + count; ++i) {
      const int twips = TwipUnits(Val(tracks[i], "w"), 1, 0, 0, 65535);
      if (!twips) return 0;
      sum += twips;
    }
    return sum;
  };
  auto* anchor = bands.front().front();
  for (int r = 0; r < area.height(); ++r) {
    auto& cells = bands[r];
    auto* first = cells.front();
    auto* props = Property(first, "tcPr", " p tbl sdt customXml ");
    if (split) {
      auto* row = rows[area.y() + r];
      auto* next = first->Next();
      for (int c = r ? 0 : 1; c < area.width(); ++c) {
        auto* cell = AppendWordCell(model, row, first, edit.cells[r * area.width() + c - 1], grid_width(area.x() + c, 1));
        if (!cell) return false;
        row->Insert(row->Take(cell), next);
      }
      if (r) { model.removed_word_nodes.push_back(row->Take(first)); continue; }
    } else {
      for (auto* cell : cells) {
        if (cell == anchor) continue;
        auto* vertical = First(cell->First(W, "tcPr"), W, "vMerge");
        if (vertical && Val(vertical) != "restart" && !has_content(cell)) {
          if (cell != first) model.removed_word_nodes.push_back(cell->parent->Take(cell));
          continue;
        }
        std::vector<Node*> content;
        for (const auto& child : cell->children) if (!child->name.empty() && !child->Is(W, "tcPr")) content.push_back(child.get());
        for (auto* child : content) {
          InheritWordNamespaces(*child, *cell);
          InheritWordNamespaces(*child, *rows[area.y() + r]);
          anchor->Insert(cell->Take(child));
        }
        if (cell == first) cell->Add("p");
        else model.removed_word_nodes.push_back(cell->parent->Take(cell));
      }
    }
    if (auto* span = props->First(W, "gridSpan")) props->Take(span);
    if (auto* merge = props->First(W, "vMerge")) props->Take(merge);
    const int span = split ? 1 : area.width();
    if (span > 1) SetWordValue(Property(props, "gridSpan", " hMerge vMerge tcBorders shd noWrap tcMar textDirection tcFitText vAlign hideMark headers "), base::NumberToString(span));
    if (!split && area.height() > 1)
      SetWordValue(Property(props, "vMerge", " tcBorders shd noWrap tcMar textDirection tcFitText vAlign hideMark headers "), r ? "continue" : "restart");
    if (const int width = grid_width(area.x(), span))
      SetTableWidth(Property(props, "tcW", " gridSpan vMerge tcBorders shd noWrap tcMar textDirection tcFitText vAlign hideMark headers "), width);
    else if (auto* old = props->First(W, "tcW")) props->Take(old);
  }
  model.modified.insert(model.package->main);
  return true;
}

using InsertedTableRows = std::map<Node*, std::pair<size_t, std::set<Node*>>>;

bool ResizeWordTable(Model& model, Node* body, Node* table, const Styles& styles, const WordTableResize& edit,
                     InsertedTableRows& inserted) {
  if (edit.anchor >= model.bindings.size() || edit.rows < 1 || edit.columns < 1 || edit.columns > 63) return false;
  const auto& anchor = model.doc->blocks[edit.anchor];
  if (!table || model.doc->track_revisions || !model.doc->word_sections.at(anchor.section).setup_editable) return false;
  for (Node* parent = table->parent; parent != body; parent = parent->parent) {
    if (!parent || !(parent->Is(W, "tc") || parent->Is(W, "tr") || parent->Is(W, "tbl"))) return false;
  }
  auto rows = table->All(W, "tr");
  if (rows.size() != size_t(edit.rows)) return false;
  for (auto* row : rows) {
    auto* props = row->First(W, "trPr");
    if (First(props, W, "ins") || First(props, W, "del") || First(props, W, "trPrChange")) return false;
  }
  using Kind = WordTableResize::Kind;
  if (edit.kind == Kind::kMerge || edit.kind == Kind::kUnmerge) return EditWordMerge(model, table, rows, edit);
  if (edit.kind == Kind::kAlignment) {
    if (edit.alignment != "left" && edit.alignment != "right" && edit.alignment != "center") return false;
    auto* props = Property(table, "tblPr", " tblGrid tr sdt customXml ");
    if (First(props, W, "tblPrChange") || First(props, W, "tblpPr")) return false;
    SetWordValue(Property(props, "jc", " tblCellSpacing tblInd tblBorders shd tblLayout tblCellMar tblLook tblCaption tblDescription tblPrChange "), edit.alignment);
    TableContext context(table, styles);
    for (int i = 0; i < edit.rows; ++i) {
      auto* tr = rows[i]->First(W, "trPr");
      auto* ex = rows[i]->First(W, "tblPrEx");
      if (First(ex, W, "tblPrExChange")) return false;
      if (auto* jc = First(ex, W, "jc")) SetWordValue(jc, edit.alignment);
      context.row_index = i;
      context.SelectStyles(rows[i], First(tr, W, "cnfStyle"), nullptr, -1, 0);
      if (context.RowProperty(tr, "jc")) SetWordValue(Property(RowProperties(rows[i]), "jc", " hidden ins del trPrChange "), edit.alignment);
    }
    model.modified.insert(model.package->main);
    return true;
  }
  if (edit.kind == Kind::kRepeatHeaders) {
    if (edit.header_rows < 0 || edit.header_rows > edit.rows) return false;
    TableContext context(table, styles);
    for (int i = 0; i < edit.rows; ++i) {
      auto* props = rows[i]->First(W, "trPr");
      context.row_index = i;
      context.SelectStyles(rows[i], First(props, W, "cnfStyle"), nullptr, -1, 0);
      auto* header = context.RowProperty(props, "tblHeader");
      const bool repeat = i < edit.header_rows;
      if (repeat != (header && On(Val(header)))) {
        RepeatTableRow(rows[i], repeat);
        model.modified.insert(model.package->main);
      }
    }
    return true;
  }

  if (edit.kind == Kind::kDeleteRow || edit.kind == Kind::kDeleteColumn)
    return DeleteWordTableTrack(model, table, rows, edit);
  const bool column = edit.kind == Kind::kAppendColumn;
  if (edit.kind != Kind::kColumnWidth && (edit.cells.size() != size_t(column ? edit.rows : edit.columns) || (column && edit.columns == 63))) return false;
  auto* grid = table->First(W, "tblGrid");
  if (First(grid, W, "tblGridChange")) return false;
  auto tracks = grid ? grid->All(W, "gridCol") : std::vector<Node*>{};
  if (tracks.size() > size_t(edit.columns)) return false;
  const int available = std::max(1, anchor.table_width ? anchor.table_width :
      model.doc->word_sections[anchor.section].ColumnBounds(0).width()) * 15;
  std::vector<int> widths(edit.columns);
  for (int i = 0; i < edit.columns; ++i) {
    const int fallback = std::max(1, available * (i + 1) / edit.columns - available * i / edit.columns);
    int width = size_t(i) < tracks.size() ? TwipUnits(Val(tracks[i], "w"), 1, 0, 0, 65535) : 0;
    widths[i] = width ? width : fallback;
  }
  if (edit.kind == Kind::kColumnWidth) {
    if (edit.width_column < 0 || edit.width_column >= edit.columns || edit.width_twips < 1 || edit.width_twips > 31680) return false;
    widths[edit.width_column] = edit.width_twips;
    std::vector<int> edges{0};
    for (const int width : widths) edges.push_back(edges.back() + width);
    auto* props = Property(table, "tblPr", " tblGrid tr sdt customXml ");
    if (First(props, W, "tblPrChange")) return false;
    SetTableWidth(Property(props, "tblW", " jc tblCellSpacing tblInd tblBorders shd tblLayout tblCellMar tblLook tblCaption tblDescription tblPrChange "), edges.back());
    SetWordAttribute(Property(props, "tblLayout", " tblCellMar tblLook tblCaption tblDescription tblPrChange "), "type", "fixed");
    grid = Property(table, "tblGrid", " tr sdt customXml ");
    for (size_t i = 0; i < widths.size(); ++i)
      SetWordAttribute(i < tracks.size() ? tracks[i] : grid->Add("gridCol"), "w", base::NumberToString(widths[i]));
    for (auto* row : rows) {
      auto* ex = row->First(W, "tblPrEx");
      if (First(ex, W, "tblPrExChange")) return false;
      if (auto* row_layout = First(ex, W, "tblLayout")) SetWordAttribute(row_layout, "type", "fixed");
      if (auto* row_width = First(ex, W, "tblW")) SetTableWidth(row_width, edges.back());
      auto* tr = row->First(W, "trPr");
      int col = Units(Val(First(tr, W, "gridBefore")), 1, 0, 0, 65535);
      if (col > edit.columns) return false;
      if (col) SetTableWidth(Property(tr, "wBefore", " wAfter cantSplit trHeight tblHeader tblCellSpacing jc hidden ins del trPrChange "), edges[col]);
      for (auto* cell : WordRowCells(row)) {
        if (cell->parent != row) return false;
        auto* tc = Property(cell, "tcPr", " p tbl sdt customXml ");
        const int span = Units(Val(First(tc, W, "gridSpan")), 1, 1, 1, 65535);
        if (col + span > edit.columns || First(tc, W, "tcPrChange") || First(tc, W, "cellMerge") ||
            First(tc, W, "cellDel") || First(tc, W, "cellIns")) return false;
        SetTableWidth(Property(tc, "tcW", " gridSpan hMerge vMerge tcBorders shd noWrap tcMar textDirection tcFitText vAlign hideMark headers "), edges[col + span] - edges[col]);
        col += span;
      }
      const int trailing = Units(Val(First(tr, W, "gridAfter")), 1, 0, 0, 65535);
      if (col + trailing > edit.columns) return false;
      if (trailing) SetTableWidth(Property(tr, "wAfter", " cantSplit trHeight tblHeader tblCellSpacing jc hidden ins del trPrChange "), edges[col + trailing] - edges[col]);
    }
    model.modified.insert(model.package->main);
    return true;
  }
  const int column_at = edit.column_position < 0 ? edit.columns : edit.column_position;
  const int donor_col = edit.donor_column < 0 ? edit.columns - 1 : edit.donor_column;
  if (column && !ExtendWordGrid(table, widths, column_at, donor_col)) return false;
  std::vector<int> edges{0};
  for (const int width : widths) edges.push_back(edges.back() + width);
  std::vector<Node*> donors(edit.columns);
  const int insert_at = edit.row_position < 0 ? edit.rows : edit.row_position;
  const int donor_row = edit.donor_row < 0 ? edit.rows - 1 : edit.donor_row;
  if (!column && (insert_at > edit.rows || donor_row >= edit.rows)) return false;
  for (int i = column ? 0 : donor_row; i < (column ? edit.rows : donor_row + 1); ++i) {
    auto* props = rows[i]->First(W, "trPr");
    int col = Units(Val(First(props, W, "gridBefore")), 1, 0, 0, 65535);
    auto cells = WordRowCells(rows[i]);
    if (cells.empty() || col > edit.columns) return false;
    const int leading = col;
    Node* following_cell = nullptr;
    Node* donor_cell = nullptr;
    bool inside_merge = false, legacy_merge_open = false;
    if (column && leading) {
      const int count = leading + (column_at < leading);
      if (count != leading) SetWordValue(First(props, W, "gridBefore"), base::NumberToString(count));
      if (auto* before = First(props, W, "wBefore")) SetTableWidth(before, edges[count]);
    }
    for (auto* cell : cells) {
      auto* tc = cell->First(W, "tcPr");
      const int span = Units(Val(First(tc, W, "gridSpan")), 1, 1, 1, 65535);
      if (col + span > edit.columns || First(tc, W, "cellDel") || First(tc, W, "cellIns") ||
          First(tc, W, "cellMerge") || First(tc, W, "tcPrChange")) return false;
      if (column) {
        if (cell->parent != rows[i]) return false;
        if (!tc) tc = cell->Add("tcPr", cell->children.empty() ? nullptr : cell->children.front().get());
        auto* legacy = First(tc, W, "hMerge");
        const auto legacy_value = Val(legacy);
        const bool continuing = legacy && legacy_merge_open && (legacy_value.empty() || legacy_value == "continue");
        legacy_merge_open = continuing || legacy_value == "restart";
        const bool expand_at_start = continuing && col == column_at;
        if (col == column_at) following_cell = cell;
        if (donor_col >= col && donor_col < col + span) donor_cell = cell;
        if (expand_at_start || (col < column_at && column_at < col + span)) {
          inside_merge = true;
          SetWordValue(Property(tc, "gridSpan", " hMerge vMerge tcBorders shd noWrap tcMar textDirection tcFitText vAlign hideMark headers "),
                       base::NumberToString(span + 1));
        }
        const int start = col + (col >= column_at && !expand_at_start);
        const int end = col + span + (col + span > column_at);
        SetTableWidth(Property(tc, "tcW", " gridSpan hMerge vMerge tcBorders shd noWrap tcMar textDirection tcFitText vAlign hideMark headers "), edges[end] - edges[start]);
      } else {
        std::fill_n(donors.begin() + col, span, cell);
      }
      col += span;
    }
    if (column) {
      auto* after = First(props, W, "gridAfter");
      const int trailing = Units(Val(after), 1, 0, 0, 65535);
      if (col + trailing != edit.columns) return false;
      if (trailing) {
        const int count = trailing + (column_at > col);
        if (count != trailing) SetWordValue(after, base::NumberToString(count));
        if (auto* value = First(props, W, "wAfter")) SetTableWidth(value, edges.back() - edges[widths.size() - count]);
      }
      if (inside_merge || column_at < leading || column_at > col) {
        if (!edit.cells[i].Text().empty()) return false;
      } else {
        if (!donor_cell) donor_cell = following_cell ? following_cell : cells.back();
        auto* added = AppendWordCell(model, rows[i], donor_cell, edit.cells[i], widths[column_at]);
        if (!added) return false;
        if (following_cell) rows[i]->Insert(rows[i]->Take(added), following_cell);
      }
    }
  }
  if (!column) {
    Node* following = insert_at < edit.rows ? rows[insert_at] : nullptr;
    std::map<int, int> continuations;
    bool repeat = false;
    if (following) {
      auto* props = following->First(W, "trPr");
      TableContext context(table, styles);
      context.row_index = insert_at;
      context.SelectStyles(following, First(props, W, "cnfStyle"), nullptr, -1, 0);
      if (auto* header = context.RowProperty(props, "tblHeader")) repeat = On(Val(header));
      int col = Units(Val(First(props, W, "gridBefore")), 1, 0, 0, 65535);
      for (auto* cell : WordRowCells(following)) {
        auto* tc = cell->First(W, "tcPr");
        const int span = Units(Val(First(tc, W, "gridSpan")), 1, 1, 1, 65535);
        if (col + span > edit.columns || First(tc, W, "cellMerge") || First(tc, W, "tcPrChange")) return false;
        if (auto* merge = First(tc, W, "vMerge"); merge && Val(merge) != "restart") {
          if (!insert_at || First(tc, W, "hMerge")) return false;
          for (int c = col; c < col + span; ++c)
            if (!edit.cells[c].Text().empty()) return false;
          continuations.emplace(col, span);
        }
        col += span;
      }
    }
    auto* row = table->Add("tr", following);
    auto& [serial, new_rows] = inserted[table];
    serial = anchor.formula_table;
    new_rows.insert(row);
    auto* old = rows[donor_row]->First(W, "trPr");
    for (auto tag : {"cantSplit", "trHeight", "tblCellSpacing", "jc"}) {
      if (auto* p = First(old, W, tag)) RowProperties(row)->Insert(CloneTableProperty(p));
    }
    RepeatTableRow(row, repeat);
    for (int col = 0; col < edit.columns;) {
      const auto merge = continuations.find(col);
      const int span = merge == continuations.end() ? 1 : merge->second;
      auto* cell = AppendWordCell(model, row, donors[col], edit.cells[col], edges[col + span] - edges[col]);
      if (!cell) return false;
      if (merge != continuations.end()) {
        auto* tc = cell->First(W, "tcPr");
        auto* width = tc->First(W, "tcW");
        Node* before = width ? width->Next() : tc->children.empty() ? nullptr : tc->children.front().get();
        if (span > 1) SetWordValue(tc->Add("gridSpan", before), base::NumberToString(span));
        tc->Add("vMerge", before);
      }
      col += span;
    }
  }
  model.modified.insert(model.package->main);
  return true;
}

Node* SplitParagraph(Node* marker, const std::string& style) {
  Node* branch = marker;
  std::unique_ptr<Node> right;
  while (branch->parent) {
    Node* parent = branch->parent;
    bool paragraph = parent->Is(W, "p");
    auto tail = parent->Clone(false);
    if (paragraph) {
      std::erase_if(tail->attrs, [](const Attribute& a) {
        return a.uri == "http://schemas.microsoft.com/office/word/2010/wordml" &&
               (a.name.ends_with(":paraId") || a.name.ends_with(":textId"));
      });
    }
    Node* props = paragraph ? parent->First(W, "pPr") : parent->Is(W, "r") ? parent->First(W, "rPr") : nullptr;
    if (props) {
      if (paragraph && !style.empty()) {
        Node* new_props = tail->Add("pPr");
        SetWordValue(new_props->Add("pStyle"), style);
        if (auto* section = props->First(W, "sectPr")) new_props->Insert(section->Clone());
      } else {
        tail->Insert(props->Clone());
      }
      if (paragraph && props->First(W, "sectPr")) props->Take(props->First(W, "sectPr"));
    }
    if (paragraph && !props && !style.empty()) SetWordValue(tail->Add("pPr")->Add("pStyle"), style);
    if (right) tail->Insert(std::move(right));
    while (Node* next = branch->Next()) tail->Insert(parent->Take(next));
    if (branch == marker) parent->Take(branch);
    if (paragraph) {
      return parent->parent->Insert(std::move(tail), parent->Next());
    }
    right = std::move(tail);
    branch = parent;
  }
  return nullptr;
}
bool ContainsTocAnnotation(const Node& node) {
  if (Namespace(node.uri) == W) {
    const auto tag = node.Local();
    if (tag.starts_with("bookmark") || tag.starts_with("comment") || tag.ends_with("RangeStart") ||
        tag.ends_with("RangeEnd") || tag == "permStart" || tag == "permEnd" || tag == "sectPr" ||
        tag == "ins" || tag == "del" || tag == "drawing" || tag == "pict" || tag == "sdt") return true;
  }
  return std::ranges::any_of(node.children, [](const auto& child) { return ContainsTocAnnotation(*child); });
}

// Field instructions do not necessarily produce a visible run. Use XML order so
// adjacent XE fields on opposite sides of a bookmark remain distinguishable.
struct FieldBookmarkScope {
  std::set<const Node*> paragraphs, fields;

  bool Read(Node* body, std::string_view name) {
    bool started = false, finished = false;
    std::string id;
    auto visit = [&](auto& self, Node* node, Node* paragraph) -> void {
      if (finished || node->Is(W, "txbxContent")) return;
      if (!started && node->Is(W, "bookmarkStart") &&
          base::EqualsCaseInsensitiveASCII(Val(node, "name"), name)) {
        id = Val(node, "id");
        started = !id.empty();
      } else if (started && node->Is(W, "bookmarkEnd") && Val(node, "id") == id) {
        finished = true;
        return;
      } else if (node->Is(W, "p")) paragraph = node;
      else if (started) {
        if (node->Is(W, "fldSimple") || node->Is(W, "fldChar")) fields.insert(node);
        if (paragraph && (node->Is(W, "t") || node->Is(W, "tab") || node->Is(W, "drawing")))
          paragraphs.insert(paragraph);
      }
      for (const auto& child : node->children) self(self, child.get(), paragraph);
    };
    visit(visit, body, nullptr);
    return finished;
  }
};

using ChapterPosition = std::pair<size_t, size_t>;
using ChapterNumbers = std::map<ChapterPosition, std::string>;

ChapterNumbers ReadChapterNumbers(Model& model, const std::u16string& id, const std::string& delimiter,
                                 size_t skip_first = SIZE_MAX, size_t skip_last = SIZE_MAX) {
  ChapterNumbers chapters;
  if (id.empty()) return chapters;
  model.doc->RefreshCaptionFields();
  for (size_t n = 0; n < model.doc->blocks.size(); ++n) {
    const auto& block = model.doc->blocks[n];
    if (block.floating_text || block.endnote_paragraph || (n >= skip_first && n <= skip_last)) continue;
    for (const auto& run : block.runs) {
      if (!run.caption || run.caption_continuation || run.caption->style_ref || run.caption->listnum || StyleKey(run.caption->target) != id) continue;
      auto number = base::UTF16ToUTF8(run.caption->hide && run.hidden_sequence_number ?
          WordNumber(*run.hidden_sequence_number, run.caption->format) : run.sequence_result.value_or(run.text));
      if (!number.empty()) chapters[{n, run.origin}] = number + delimiter;
    }
  }
  return chapters;
}

std::string ChapterPrefix(const ChapterNumbers& chapters, size_t block, size_t run) {
  auto it = chapters.upper_bound({block, run});
  return it == chapters.begin() ? std::string() : std::prev(it)->second;
}

// Rewrite the TOC result, keeping both boundary runs, the
// containing content control and everything outside the outer field.
bool UpdateContentsField(Model& model, Node* body, const Model::ContentsField& field, const TocUpdate& update, const Styles& styles,
                         std::set<int>& ids, int& next_id) {
  Node* simple = field.separate->Is(W, "fldSimple") ? field.separate.get() : nullptr;
  Node* begin_run = simple ? simple : field.separate->parent.get();
  Node* end_run = simple ? simple : field.end->parent.get();
  if (!begin_run || !end_run || (!simple && (begin_run == end_run || !begin_run->Is(W, "r") || !end_run->Is(W, "r"))))
    return false;
  Node* first = begin_run->parent, *last = end_run->parent;
  if (!first || !last || !first->Is(W, "p") || !last->Is(W, "p") || first->parent != last->parent) return false;
  Node* container = first->parent;
  if (!container || !(container->Is(W, "body") || container->Is(W, "sdtContent"))) return false;
  std::map<Node*, size_t> positions;
  for (size_t n = 0; n < model.bindings.size(); ++n) positions.emplace(model.bindings[n].container.get(), n);
  if (!positions.contains(first) || !positions.contains(last)) return false;
  size_t start = positions[first], finish = positions[last];
  if (start > finish || finish >= update.pages.size()) return false;
  const auto tokens = FieldTokens(field.instruction);
  std::u16string chapter_id;
  std::string chapter_delimiter = "-";
  std::optional<std::string> entry_separator;
  for (size_t j = 1; j + 1 < tokens.size(); ++j) {
    if (base::EqualsCaseInsensitiveASCII(tokens[j], "\\s")) chapter_id = StyleKey(tokens[++j]);
    else if (base::EqualsCaseInsensitiveASCII(tokens[j], "\\d")) chapter_delimiter = tokens[++j];
    else if (base::EqualsCaseInsensitiveASCII(tokens[j], "\\p")) entry_separator = tokens[++j];
  }
  const auto chapters = ReadChapterNumbers(model, chapter_id, chapter_delimiter, start, finish);
  auto chapter_prefix = [&](size_t target) { return ChapterPrefix(chapters, target, SIZE_MAX); };
  if (!update.entire) {
    for (size_t n = start; n <= finish; ++n) {
      const auto& block = model.doc->blocks[n];
      for (size_t r = 0; r < block.runs.size(); ++r) {
        const auto& run = block.runs[r];
        if (!run.toc_page || r >= model.bindings[n].leaves.size()) continue;
        auto label = update.page_results.find({block.source_index, run.origin});
        if (label == update.page_results.end()) continue;
        auto* leaf = model.bindings[n].leaves[r];
        if (!chapter_id.empty() && run.field_code == "PAGEREF") {
          auto target = model.doc->bookmarks.find(run.field_target);
          if (target != model.doc->bookmarks.end()) {
            // The prefix belongs outside PAGEREF so live pagination preserves it.
            auto prefix = chapter_prefix(target->second.block);
            Node* tab = nullptr;
            for (size_t k = r; k > 0; --k) {
              auto* previous = model.bindings[n].leaves[k - 1];
              if (previous->Is(W, "tab") || (entry_separator && previous->Is(W, "t") && previous->Value() == *entry_separator)) {
                tab = previous->parent;
                break;
              }
            }
            if (tab && tab->parent) {
              std::vector<Node*> prefix_text;
              Node* boundary = tab->Next();
              for (; boundary; boundary = boundary->Next()) {
                if (boundary->name.starts_with('#')) continue;
                if (!boundary->Is(W, "r") || boundary->First(W, "fldChar") || boundary->First(W, "instrText")) break;
                if (std::ranges::any_of(boundary->children, [](const auto& child) {
                      return !child->name.starts_with('#') && !child->Is(W, "rPr") && !child->Is(W, "t");
                    })) break;
                for (auto* text : boundary->All(W, "t")) prefix_text.push_back(text);
              }
              if (boundary && (boundary->Is(W, "fldSimple") || Val(First(boundary, W, "fldChar"), "fldCharType") == "begin")) {
                if (prefix_text.empty() && !prefix.empty()) prefix_text.push_back(tab->parent->Add("r", boundary)->Add("t"));
                for (size_t k = 0; k < prefix_text.size(); ++k) {
                  const std::string desired = k ? std::string() : prefix;
                  if (prefix_text[k]->Value() == desired) continue;
                  prefix_text[k]->SetText(desired, true);
                  model.modified.insert(model.package->main);
                }
              }
            }
          }
        }
        if (leaf->Is(W, "t") ? leaf->Value() == base::UTF16ToUTF8(label->second) : label->second.empty()) continue;
        if (!model.WriteWordField(leaf, run, label->second)) return false;
        model.modified.insert(model.package->main);
      }
    }
    return true;
  }
  if (simple && ContainsTocAnnotation(*simple)) return false;
  int low = 1, high = 3, omit_low = 0, omit_high = 0;
  std::optional<FieldBookmarkScope> scope;
  bool links = false, outline = false, headings_requested = false, custom_requested = false;
  std::optional<std::string> tc_type;
  int tc_low = 1, tc_high = 9;
  std::u16string caption_sequence;
  bool caption_text_only = false, preserve_tabs = false, preserve_breaks = false;
  std::map<std::string, int> style_levels;
  for (size_t j = 1; j < tokens.size(); ++j) {
    auto key = base::ToLowerASCII(tokens[j]);
    if ((key == "\\s" || key == "\\d" || key == "\\p") && j + 1 < tokens.size()) { ++j; continue; }
    if (key == "\\w") preserve_tabs = true;
    else if (key == "\\x") preserve_breaks = true;
    else if (key == "\\h") links = true;
    else if (key == "\\u") outline = true;
    else if (key == "\\z") continue;
    else if ((key == "\\c" || key == "\\a") && ++j < tokens.size() && !tokens[j].empty()) {
      caption_sequence = StyleKey(tokens[j]);
      caption_text_only = key == "\\a";
    } else if (key == "\\t" && ++j < tokens.size()) {
      custom_requested = true;
      const auto list = tokens[j];
      auto pairs = base::SplitStringPiece(list, list.contains(';') ? ";" : ",",
                                          base::TRIM_WHITESPACE, base::SPLIT_WANT_ALL);
      if (pairs.empty() || pairs.size() % 2) return false;
      for (size_t i = 0; i < pairs.size(); i += 2) {
        int level;
        if (pairs[i].empty() || !base::StringToInt(pairs[i + 1], &level) || level < 1 || level > 9) return false;
        auto it = styles.paragraph_names.find(StyleKey(pairs[i]));
        if (it != styles.paragraph_names.end()) style_levels[it->second] = level;
      }
    } else if (key == "\\b" && j + 1 < tokens.size()) {
      if (!scope.emplace().Read(body, tokens[++j])) return false;
    } else if (key == "\\f") {
      tc_type = "";
      if (j + 1 < tokens.size() && !tokens[j + 1].starts_with('\\')) tc_type = tokens[++j];
    } else if (key == "\\o" || key == "\\n" || key == "\\l") {
      const bool headings = key == "\\o";
      headings_requested |= headings;
      int first_level = 1, last_level = 9;
      if (j + 1 < tokens.size() && !tokens[j + 1].starts_with('\\')) {
        auto range = base::SplitStringPiece(tokens[++j], "-", base::TRIM_WHITESPACE, base::SPLIT_WANT_ALL);
        if (range.size() != 2 || !base::StringToInt(range[0], &first_level) ||
            !base::StringToInt(range[1], &last_level) || first_level < 1 || last_level > 9 ||
            first_level > last_level) return false;
      }
      if (key == "\\l") {
        if (!tc_type) tc_type = "";
        tc_low = first_level;
        tc_high = last_level;
      } else if (headings) { low = first_level; high = last_level; }
      else { omit_low = first_level; omit_high = last_level; }
    } else return false;
  }
  // Deal with paragraph-contained boundaries only. In particular, never
  // discard a section break or a table embedded in an unusual cached result.
  for (size_t n = start; n <= finish; ++n) {
    auto* p = model.bindings[n].container.get();
    if (p->parent != container || !p->Is(W, "p") || First(p->First(W, "pPr"), W, "sectPr")) return false;
  }
  for (auto* node = first; node != last; node = node->Next())
    if (!node || (!node->name.empty() && !node->Is(W, "p"))) return false;
  for (size_t n = start; n <= finish; ++n) {
    bool result = n != start;
    for (const auto& child : model.bindings[n].container->children) {
      if (child.get() == end_run) break;
      if (result && ContainsTocAnnotation(*child)) return false;
      if (child.get() == begin_run) result = true;
    }
  }
  struct Heading {
    int level;
    std::string title, bookmark, page;
    bool caption, omit_page;
    Node* mark_before = nullptr;
    std::string chapter;
  };
  std::vector<Heading> headings;
  if (!caption_sequence.empty()) model.doc->RefreshCaptionFields();
  for (size_t n = 0; n < model.doc->blocks.size(); ++n) {
    const auto& block = model.doc->blocks[n];
    if ((n >= start && n <= finish) || block.floating_text || block.endnote_paragraph) continue;
    Node* p = model.bindings[n].container;
    if (!p || !p->Is(W, "p")) continue;
    std::vector<Heading> entries;
    if (!scope || scope->paragraphs.contains(p)) {
      int level = block.outline + 1;
      const auto sequence = caption_sequence.empty() ? block.runs.end() : std::ranges::find_if(block.runs, [&](const Run& run) {
        return run.caption && !run.caption->style_ref && !run.caption->listnum && !run.caption_continuation &&
               StyleKey(run.caption->target) == caption_sequence;
      });
      const bool caption = sequence != block.runs.end();
      if (caption) level = 1;
      else if (auto it = style_levels.find(block.style); it != style_levels.end()) level = it->second;
      else if (!outline || level < low || level > high) {
        const bool use_styles = headings_requested || (!outline && !custom_requested && caption_sequence.empty() && !tc_type);
        level = use_styles ? block.style_outline + 1 : 0;
        if (level < low || level > high) level = 0;
      }
      if (level > 0) {
        std::u16string label;
        auto caption_begin = block.runs.begin();
        if (caption && caption_text_only) {
          caption_begin = sequence + 1;
          while (caption_begin != block.runs.end() && caption_begin->caption == sequence->caption &&
                 caption_begin->caption_continuation) ++caption_begin;
        }
        for (auto it = caption_begin; it != block.runs.end(); ++it) {
          if (it->hidden) continue;
          if (it->hard_page_break || it->column_break) label += u' ';
          else label += it->sequence_result ? *it->sequence_result : it->text;
        }
        if (caption && caption_text_only) {
          auto text = base::TrimWhitespace(label, base::TRIM_LEADING);
          if (!text.empty()) {
            const auto rest = text.substr(1);
            const auto trimmed = base::TrimWhitespace(rest, base::TRIM_LEADING);
            if (text.front() == u':' || text.front() == u'：' ||
                (trimmed.size() != rest.size() && std::u16string_view(u".．-–—").contains(text.front())))
              text = trimmed;
          }
          label = std::u16string(text);
        }
        if (!label.empty()) {
          if (!(caption && caption_text_only) && !block.list_marker.text.empty()) label = block.list_marker.text + u" " + label;
          entries.push_back({level, base::UTF16ToUTF8(label), {}, {}, caption, false});
        }
      }
    }
    if (tc_type) {
      auto marked = model.contents_entries.find(p);
      if (marked != model.contents_entries.end()) for (const auto& entry : marked->second) {
        if (entry.level < tc_low || entry.level > tc_high || (scope && !scope->fields.contains(entry.field)) ||
            (!tc_type->empty() && !base::EqualsCaseInsensitiveASCII(*tc_type, entry.type))) continue;
        auto page = update.contents_entry_pages.find({entry.position.block, entry.position.first_run});
        Node* anchor = entry.field;
        if (anchor->Is(W, "fldChar")) anchor = anchor->parent;
        entries.push_back({entry.level, entry.title, {},
            base::UTF16ToUTF8(page == update.contents_entry_pages.end() ? update.pages[n] : page->second),
            false, entry.omit_page, anchor});
      }
    }
    if (entries.empty()) continue;
    bool in_textbox = false;
    for (Node* parent = p->parent; parent; parent = parent->parent)
      if (parent->Is(W, "txbxContent")) { in_textbox = true; break; }
    if (in_textbox) continue;
    for (auto& entry : entries) {
      Node* parent = entry.mark_before ? entry.mark_before->parent.get() : p;
      if (!parent) return false;
      const std::string_view key = entry.mark_before ? "_TocCrOfficeTC" : "_Toc";
      for (const auto& child : parent->children) {
        if (!child->Is(W, "bookmarkStart")) continue;
        auto candidate = Val(child.get(), "name");
        if (!candidate.starts_with(key)) continue;
        if (entry.mark_before) {
          auto* end = child->Next();
          if (!end || !end->Is(W, "bookmarkEnd") || Val(end, "id") != Val(child.get(), "id") ||
              end->Next() != entry.mark_before) continue;
        } else if (candidate.starts_with("_TocCrOfficeTC")) continue;
        auto found = model.doc->bookmarks.find(candidate);
        if (found == model.doc->bookmarks.end() || found->second.block == block.source_index) {
          entry.bookmark = candidate;
          break;
        }
      }
      if (entry.bookmark.empty()) {
        do {
          if (next_id == INT_MAX) return false;
          ++next_id;
          entry.bookmark = (entry.mark_before ? "_TocCrOfficeTC" : "_TocCrOffice") + base::NumberToString(next_id);
        } while (ids.contains(next_id) || model.doc->bookmarks.contains(entry.bookmark));
        ids.insert(next_id);
        Node* before = entry.mark_before;
        if (!before) {
          auto* props = p->First(W, "pPr");
          before = props ? props->Next() : p->children.empty() ? nullptr : p->children.front().get();
        }
        auto* mark = parent->Add("bookmarkStart", before);
        SetWordAttribute(mark, "name", entry.bookmark);
        SetWordAttribute(mark, "id", base::NumberToString(next_id));
        SetWordAttribute(parent->Add("bookmarkEnd", entry.mark_before), "id", base::NumberToString(next_id));
      }
      if (!entry.mark_before) entry.page = base::UTF16ToUTF8(update.pages[n]);
      entry.chapter = chapter_prefix(n);
      headings.push_back(std::move(entry));
    }
  }
  // Keep the source paragraph and tab formatting for each TOC level.
  std::map<int, std::unique_ptr<Node>> formats;
  std::string figure_style = "TableofFigures";
  if (auto it = styles.paragraph_names.find(u"table of figures"); it != styles.paragraph_names.end())
    figure_style = it->second;
  for (size_t n = start; n <= finish; ++n) {
    auto* props = model.bindings[n].container->First(W, "pPr");
    const auto style = base::ToLowerASCII(Val(First(props, W, "pStyle")));
    if (!caption_sequence.empty() && base::EqualsCaseInsensitiveASCII(style, figure_style))
      formats.try_emplace(0, props->Clone());
    else if (style.size() == 4 && style.starts_with("toc") && style[3] >= '1' && style[3] <= '9')
      formats.try_emplace(style[3] - '0', props->Clone());
  }
  // Detach the old cache while bindings still own raw pointers into it.
  // The caller retains removed nodes until Model and its bindings go away.
  auto remove = [&](Node* node) { model.removed_word_nodes.push_back(node->parent->Take(node)); };
  if (simple) {
    // A multi-paragraph cached result needs complex field boundaries.
    auto* begin = first->Add("r", simple)->Add("fldChar");
    SetWordAttribute(begin, "fldCharType", "begin");
    if (auto* data = simple->First(W, "fldData")) begin->Insert(data->Clone());
    first->Add("r", simple)->Add("instrText")->SetText(field.instruction, true);
    begin_run = first->Add("r", simple);
    SetWordAttribute(begin_run->Add("fldChar"), "fldCharType", "separate");
    end_run = first->Add("r", simple);
    SetWordAttribute(end_run->Add("fldChar"), "fldCharType", "end");
    remove(simple);
  }
  for (auto* n = begin_run->Next(); n && n != end_run;) {
    auto* next = n->Next(); remove(n); n = next;
  }
  if (first != last) {
    for (auto* n = first->Next(); n && n != last;) {
      auto* next = n->Next(); remove(n); n = next;
    }
    for (auto* n = last->children.front().get(); n && n != end_run;) {
      auto* next = n->Next();
      if (!n->Is(W, "pPr")) remove(n);
      n = next;
    }
  }
  Node* output = first;
  for (size_t j = 0; j < headings.size(); ++j) {
    const auto& entry = headings[j];
    if (j) output = container->Add("p", first == last ? output->Next() : last);
    auto fmt = formats.find(entry.caption ? 0 : entry.level);
    if (auto* old = output->First(W, "pPr")) remove(old);
    Node* before = output->children.empty() ? nullptr : output->children.front().get();
    auto* props = fmt == formats.end() ? output->Add("pPr", before) : output->Insert(fmt->second->Clone(), before);
    auto* style = props->First(W, "pStyle");
    if (!style) style = props->Add("pStyle", props->children.empty() ? nullptr : props->children.front().get());
    SetWordValue(style, entry.caption ? figure_style : "TOC" + base::NumberToString(entry.level));
    Node* boundary = first == last && !j ? end_run : nullptr;
    auto* label = links ? output->Add("hyperlink", boundary) : output;
    if (links) SetWordAttribute(label, "anchor", entry.bookmark);
    Node* at = links ? nullptr : boundary;
    auto* title = label->Add("r", at);
    std::string part;
    for (char ch : entry.title) {
      if ((ch == '\t' && preserve_tabs) || (ch == '\n' && preserve_breaks)) {
        if (!part.empty()) title->Add("t")->SetText(part, true);
        part.clear();
        title->Add(ch == '\t' ? "tab" : "br");
      } else part += ch == '\t' || ch == '\n' ? ' ' : ch;
    }
    if (!part.empty()) title->Add("t")->SetText(part, true);
    if (entry.omit_page || (entry.level >= omit_low && entry.level <= omit_high)) continue;
    auto* separator = label->Add("r", at);
    if (entry_separator) separator->Add("t")->SetText(*entry_separator, true);
    else separator->Add("tab");
    if (!entry.chapter.empty()) label->Add("r", at)->Add("t")->SetText(entry.chapter, true);
    auto marker = [&](const char* type) {
      SetWordAttribute(label->Add("r", at)->Add("fldChar"), "fldCharType", type);
    };
    marker("begin");
    label->Add("r", at)->Add("instrText")->SetText(" PAGEREF " + entry.bookmark + (links ? " \\h " : " "), true);
    marker("separate");
    label->Add("r", at)->Add("t")->SetText(entry.page);
    marker("end");
  }
  if (first == last && output != first) {
    while (end_run) {
      auto* next = end_run->Next();
      output->Insert(first->Take(end_run));
      end_run = next;
    }
  }
  return true;
}

// Chromium's trimmed ICU data omits the Unihan collator. Use the ranks from
// the matching ICU release and retain locale collation for non-Han spans.
int HanIndexRank(char32_t cp) {
  struct Span { char32_t first, last; int rank; };
  static constexpr Span spans[] = {
#include "crOffice/engine/han_index_order.inc"
  };
  auto it = std::ranges::lower_bound(spans, cp, {}, &Span::last);
  return it != std::end(spans) && it->first <= cp ? it->rank + int(cp - it->first) : -1;
}

int CompareIndexTitle(std::u16string_view a, std::u16string_view b, const icu::Collator& collator, bool radical) {
  if (!radical) return base::i18n::CompareString16WithCollator(collator, a, b);
  auto span = [](std::u16string_view text, int& rank) {
    size_t end = 0;
    while (end < text.size()) {
      size_t next = end;
      UChar32 cp;
      U16_NEXT(text, next, text.size(), cp);
      const int value = HanIndexRank(cp);
      if (end == 0) rank = value;
      if (value >= 0) return end ? end : next;
      end = next;
    }
    return end;
  };
  while (!a.empty() && !b.empty()) {
    int ar = -1, br = -1;
    const size_t an = span(a, ar), bn = span(b, br);
    if (ar != br) return ar < br ? -1 : 1;
    if (ar < 0) {
      const auto order = base::i18n::CompareString16WithCollator(collator, a.substr(0, an), b.substr(0, bn));
      if (order != UCOL_EQUAL) return order;
    }
    a.remove_prefix(an);
    b.remove_prefix(bn);
  }
  return a.empty() == b.empty() ? 0 : a.empty() ? -1 : 1;
}

// Section properties describe the text ending at their paragraph. Bound the
// index on both sides so following text keeps its original column layout.
bool SetIndexColumns(Node* body, Node* first, Node* last, int count) {
  if (first->parent != body || last->parent != body) return false;
  auto section_at = [](Node* p) { return First(First(p, W, "pPr"), W, "sectPr"); };
  Node* section = nullptr;
  for (Node* n = last; n; n = n->Next()) {
    section = n->Is(W, "sectPr") ? n : section_at(n);
    if (section) break;
  }
  if (!section) section = body->Add("sectPr");
  const auto existing = Units(Val(First(section, W, "cols"), "num"), 1, 1, 1, 64);
  if (existing == count) return true;
  auto end_at = [&](Node* p) {
    auto* props = p->First(W, "pPr");
    if (!props) props = p->Add("pPr", p->children.empty() ? nullptr : p->children.front().get());
    return props->Insert(section->Clone(), props->First(W, "pPrChange"));
  };
  Node* previous = nullptr;
  for (const auto& n : body->children) {
    if (n.get() == first) break;
    if (!n->name.empty()) previous = n.get();
  }
  auto continuous = [](Node* sect) {
    SetWordValue(Property(sect, "type", " pgSz pgMar paperSrc pgBorders lnNumType pgNumType cols formProt vAlign noEndnote titlePg textDirection bidi rtlGutter docGrid printerSettings sectPrChange "), "continuous");
    if (auto* page = sect->First(W, "pgNumType")) RemoveAttributes(page, {"start"});
    if (auto* title = sect->First(W, "titlePg")) sect->Take(title);
  };
  const bool split_start = previous && !section_at(previous);
  if (split_start) end_at(previous->Is(W, "p") ? previous : body->Add("p", first));
  auto* index_section = section_at(last);
  if (!index_section) {
    index_section = end_at(last);
    continuous(section);
  }
  if (split_start) continuous(index_section);
  auto* columns = Property(index_section, "cols", " formProt vAlign noEndnote titlePg textDirection bidi rtlGutter docGrid printerSettings sectPrChange ");
  for (auto* col : columns->All(W, "col")) columns->Take(col);
  SetWordAttribute(columns, "equalWidth", "1");
  SetWordAttribute(columns, "num", base::NumberToString(count));
  return true;
}

bool UpdateIndex(Model& model, Node* body, const std::vector<DocumentEdits::IndexPages>& pages) {
  if (model.doc->index_entries.size() != pages.size() || model.index_entry_fields.size() != pages.size() ||
      model.unsupported_index) return false;
  struct Page { DocumentEdits::IndexPages labels; bool bold, italic, cross_reference; };
  struct Entry { std::string title; std::vector<Page> pages; std::map<std::pair<DocumentEdits::IndexPages, bool>, size_t> positions; };
  struct PathLess {
    std::shared_ptr<const icu::Collator> collator;
    bool radical;
    bool operator()(const std::vector<std::u16string>& a, const std::vector<std::u16string>& b) const {
      return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end(), [&](const auto& x, const auto& y) {
        return CompareIndexTitle(x, y, *collator, radical) < 0;
      });
    }
  };
  using Entries = std::map<std::vector<std::u16string>, Entry, PathLess>;
  auto index_key = [](const std::optional<std::string>& type) {
    return type ? std::optional(StyleKey(*type)) : std::nullopt;
  };
  std::map<std::optional<std::u16string>, std::vector<size_t>> by_type;
  for (size_t n = 0; n < pages.size(); ++n)
    by_type[index_key(model.doc->index_entries[n].type)].push_back(n);
  std::map<std::tuple<std::optional<std::u16string>, std::string, char, std::string, std::u16string, std::string>, Entries> cached_entries;
  if (model.indexes.empty()) {
    auto* field = body->Add("p", body->First(W, "sectPr"))->Add("fldSimple");
    SetWordAttribute(field, "instr", " INDEX ");
    model.indexes.push_back({field, field, " INDEX "});
  }
  for (const auto& field : model.indexes) {
    std::string separator = ", ", list_separator = ", ", range_separator = "–", cross_separator = ". ";
    std::optional<std::string> type;
    std::string bookmark;
    std::u16string chapter;
    std::string chapter_delimiter = "-";
    int column_count = 0;
    std::optional<std::string> heading_format;
    bool run_in = false;
    std::optional<std::pair<std::u16string, std::u16string>> initials;
    bool include_symbols = false;
    char order = 0;
    std::string language;
    const auto tokens = FieldTokens(field.instruction);
    for (size_t i = 1; i < tokens.size();) {
      auto option = base::ToLowerASCII(tokens[i++]);
      if (option == "\\r") { run_in = true; continue; }
      if (i == tokens.size()) return false;
      if (option == "\\p") {
        auto range = base::i18n::FoldCase(base::UTF8ToUTF16(tokens[i++]));
        include_symbols = range.starts_with(u'!');
        if (include_symbols) range.erase(0, 1);
        if (range.starts_with(u"--") && include_symbols) range.erase(0, 1);
        const size_t dash = range.find(u'-');
        initials.emplace(range.substr(0, dash), dash == range.npos ? range : range.substr(dash + 1));
        auto single = [](const auto& text) {
          return text.size() == 1 || (text.size() == 2 && U16_IS_LEAD(text[0]) && U16_IS_TRAIL(text[1]));
        };
        if ((!initials->first.empty() && !single(initials->first)) ||
            (!initials->second.empty() && !single(initials->second)) ||
            (!single(initials->first) && !include_symbols) ||
            (dash != range.npos && initials->second.empty())) return false;
        continue;
      }
      if (option == "\\o") {
        auto value = base::ToUpperASCII(tokens[i++]);
        if (value != "S" && value != "P") return false;
        order = value.front();
      } else if (option == "\\z") {
        const auto argument = tokens[i++];
        uint32_t lcid;
        UErrorCode status = U_ZERO_ERROR;
        if (base::StringToUint(argument, &lcid)) {
          char name[ULOC_FULLNAME_CAPACITY];
          const int length = uloc_getLocaleForLCID(lcid, name, sizeof(name), &status);
          if (U_FAILURE(status) || length <= 0 || length >= int(sizeof(name))) return false;
          language.assign(name, length);
        } else {
          auto locale = icu::Locale::forLanguageTag(argument, status);
          if (U_FAILURE(status) || !*locale.getLanguage()) return false;
          language = locale.getName();
        }
      } else if (option == "\\c") {
        if (!base::StringToInt(tokens[i++], &column_count) || column_count < 1 || column_count > 4) return false;
      } else if (option == "\\h") heading_format = std::string(tokens[i++]);
      else if (option == "\\e") separator = tokens[i++];
      else if (option == "\\l") list_separator = tokens[i++];
      else if (option == "\\k") cross_separator = tokens[i++];
      else if (option == "\\s") chapter = StyleKey(tokens[i++]);
      else if (option == "\\d") chapter_delimiter = tokens[i++];
      else if (option == "\\g") range_separator = tokens[i++];
      else if (option == "\\f") type = tokens[i++];
      else if (option == "\\b") {
        bookmark = tokens[i++];
        if (bookmark.empty()) return false;
      } else return false;
    }
    auto type_key = index_key(type);
    if (!order && !language.empty()) {
      if (std::string_view(icu::Locale(language.c_str()).getLanguage()) == "zh") order = 'S';
    } else if (!order && !model.doc->blocks.empty()) {
      const auto& mark = model.doc->blocks.front().mark;
      if (base::StartsWith(mark.east_asian_language, "zh", base::CompareCase::INSENSITIVE_ASCII) ||
          base::StartsWith(mark.language, "zh", base::CompareCase::INSENSITIVE_ASCII) ||
          std::string_view(icu::Locale::getDefault().getLanguage()) == "zh") order = 'S';
    }
    auto cache_key = std::tuple(type_key, bookmark, order, language, chapter, chapter_delimiter);
    auto cache = cached_entries.find(cache_key);
    const bool inserted = cache == cached_entries.end();
    if (inserted) {
      UErrorCode status = U_ZERO_ERROR;
      auto locale = order ? icu::Locale(order == 'P' ? "zh@collation=pinyin" : "zh") :
                    language.empty() ? icu::Locale::getDefault() : icu::Locale(language.c_str());
      std::shared_ptr<icu::Collator> collator(icu::Collator::createInstance(locale, status));
      if (U_FAILURE(status) || !collator) return false;
      cache = cached_entries.try_emplace(std::move(cache_key), PathLess{std::move(collator), order == 'S'}).first;
    }
    auto& entries = cache->second;
    if (inserted) {
      std::optional<FieldBookmarkScope> scope;
      if (!bookmark.empty() && !scope.emplace().Read(body, bookmark)) return false;
      const auto chapters = ReadChapterNumbers(model, chapter, chapter_delimiter);
      auto prefix = [&](const Bookmark& mark) {
        // A bookmark or XE position lies before its first original run.
        const auto next = chapters.lower_bound({model.doc->BookmarkBlock(mark), mark.first_run});
        return next == chapters.begin() ? std::u16string() : base::UTF8ToUTF16(std::prev(next)->second);
      };
      for (size_t n : by_type[type_key]) {
        if (scope && !scope->fields.contains(model.index_entry_fields[n])) continue;
        const auto& xe = model.doc->index_entries[n];
        std::vector<std::u16string> path;
        for (const auto& level : xe.levels) {
          path.push_back(base::i18n::FoldCase(base::UTF8ToUTF16(level)));
          auto& parent = entries[path];
          if (parent.title.empty()) parent.title = level;
        }
        auto& entry = entries.at(path);
        const bool cross = !xe.cross_reference.empty();
        auto label = cross ? DocumentEdits::IndexPages{base::UTF8ToUTF16(xe.cross_reference), {}} : pages[n];
        if (!cross && !chapters.empty()) {
          if (xe.range_bookmark.empty()) label.first.insert(0, prefix(xe.position));
          else {
            const auto first = model.doc->bookmarks.find(xe.range_bookmark);
            const auto last = model.doc->bookmark_ends.find(xe.range_bookmark);
            if (first == model.doc->bookmarks.end() || last == model.doc->bookmark_ends.end()) return false;
            label.first.insert(0, prefix(first->second));
            if (!label.second.empty()) label.second.insert(0, prefix(last->second));
          }
        }
        auto [it, added] = entry.positions.try_emplace(std::pair(label, cross), entry.pages.size());
        if (added) entry.pages.push_back({std::move(label), xe.bold, xe.italic, cross});
        else { entry.pages[it->second].bold |= xe.bold; entry.pages[it->second].italic |= xe.italic; }
      }
    }
    auto remove = [&](Node* node) { model.removed_word_nodes.push_back(node->parent->Take(node)); };
    Node* output = field.separate;
    Node* before = nullptr;
    Node* result_end = field.end;
    const bool paragraphs = column_count || heading_format.has_value();
    if (paragraphs && output->Is(W, "fldSimple")) {
      auto* p = output->parent.get();
      if (!p || !p->Is(W, "p") || ContainsTocAnnotation(*output)) return false;
      auto marker = [&](const char* kind) {
        auto* boundary = p->Add("r", output)->Add("fldChar");
        SetWordAttribute(boundary, "fldCharType", kind);
        return boundary;
      };
      marker("begin");
      p->Add("r", output)->Add("instrText")->SetText(field.instruction, true);
      auto* separator_node = marker("separate");
      result_end = marker("end");
      remove(output);
      output = separator_node;
    }
    if (output->Is(W, "fldSimple")) {
      for (const auto& child : output->children) if (ContainsTocAnnotation(*child)) return false;
      while (!output->children.empty()) remove(output->children.back().get());
    } else {
      auto* first = output->parent.get();
      auto* end = result_end->parent.get();
      if (!first || !end || first == end || !first->Is(W, "r") || !end->Is(W, "r") ||
          !first->parent || !end->parent || !first->parent->Is(W, "p") || !end->parent->Is(W, "p") ||
          first->parent->parent != end->parent->parent || output->Next()) return false;
      output = first->parent;
      auto* last = end->parent.get();
      // Retain section breaks, annotations and content outside the result.
      for (auto* p = output; ; p = p->Next()) {
        if (!p || (!p->name.empty() && !p->Is(W, "p"))) return false;
        for (auto* run = p == output ? first->Next() : p->children.empty() ? nullptr : p->children.front().get();
             run && run != end; run = run->Next())
          if (!(paragraphs && p == last && run->Is(W, "pPr")) && ContainsTocAnnotation(*run)) return false;
        if (p == last) break;
      }
      if (output == last) {
        auto* cursor = first->Next();
        while (cursor && cursor != end) cursor = cursor->Next();
        if (!cursor) return false;
      }
      while (first->Next() && first->Next() != end) remove(first->Next());
      if (output != last) {
        while (output->Next() != last) remove(output->Next());
        if (auto* sect = First(last->First(W, "pPr"), W, "sectPr")) {
          auto* props = output->First(W, "pPr");
          if (!props) props = output->Add("pPr", output->children.front().get());
          if (props->First(W, "sectPr")) return false;
          props->Insert(sect->parent->Take(sect), props->First(W, "pPrChange"));
        }
        for (auto* run = end; run;) {
          auto* next = run->Next();
          InheritWordNamespaces(*run, *last);
          output->Insert(last->Take(run));
          run = next;
        }
        remove(last);
      }
      before = end;
    }
    Node* first_paragraph = output;
    auto* section = paragraphs ? First(output->First(W, "pPr"), W, "sectPr") : nullptr;
    // Keep surrounding inline text in its own paragraph when expanding an index.
    if (paragraphs && before) {
      Node* begin = nullptr;
      for (const auto& run : output->children) {
        if (run.get() == before) break;
        if (Val(First(run.get(), W, "fldChar"), "fldCharType") == "begin") begin = run.get();
      }
      if (begin) {
        bool prefix = false;
        for (const auto& run : output->children) {
          if (run.get() == begin) break;
          prefix |= !run->name.empty() && !run->Is(W, "pPr");
        }
        if (prefix) {
          auto* leading = output->parent->Add("p", output);
          if (auto* props = output->First(W, "pPr")) {
            auto* copy = leading->Insert(props->Clone());
            if (auto* sect = copy->First(W, "sectPr")) copy->Take(sect);
          }
          for (Node* run = output->children.front().get(); run != begin;) {
            auto* next = run->Next();
            if (!run->Is(W, "pPr")) leading->Insert(output->Take(run));
            run = next;
          }
        }
      }
      if (before->Next()) {
        auto* suffix = output->parent->Add("p", output->Next());
        if (auto* props = output->First(W, "pPr")) suffix->Insert(props->Clone());
        while (auto* next = before->Next()) suffix->Insert(output->Take(next));
        if (section) { section->parent->Take(section); section = nullptr; }
      }
    }
    bool first_entry = true;
    auto line = [&](const std::string& style) {
      if (paragraphs) {
        if (!first_entry) {
          auto* next = output->parent->Add("p", output->Next());
          next->Insert(output->Take(before));
          output = next;
        }
        auto* props = output->First(W, "pPr");
        if (!props) props = output->Add("pPr", output->children.front().get());
        auto* current = props->First(W, "pStyle");
        if (!current) current = props->Add("pStyle", props->children.empty() ? nullptr : props->children.front().get());
        SetWordValue(current, style);
      } else if (!first_entry) output->Add("r", before)->Add("br");
      first_entry = false;
    };
    std::u16string previous_initial;
    size_t previous_depth = 0;
    const auto ordering = entries.key_comp();
    std::unique_ptr<icu::Collator> initial_collator;
    if (initials) {
      initial_collator.reset(ordering.collator->clone());
      if (!initial_collator) return false;
      initial_collator->setStrength(icu::Collator::PRIMARY);
    }
    for (const auto& [key, entry] : entries) {
      if (key.front().empty()) continue;
      size_t offset = 0;
      UChar32 cp;
      U16_NEXT(key.front(), offset, key.front().size(), cp);
      const auto first = std::u16string_view(key.front()).substr(0, offset);
      if (initials) {
        if (!u_isalpha(cp)) {
          if (!include_symbols) continue;
        } else {
          auto compare = [&](const auto& bound) { return CompareIndexTitle(first, bound, *initial_collator, ordering.radical); };
          if (initials->second.empty() || (!initials->first.empty() && compare(initials->first) < 0) ||
              compare(initials->second) > 0) continue;
        }
      }
      if (heading_format && key.size() == 1) {
        auto initial = base::i18n::ToUpper(first);
        if (initial != previous_initial) {
          auto title = *heading_format;
          base::ReplaceSubstringsAfterOffset(&title, 0, "A", base::UTF16ToUTF8(initial));
          line("IndexHeading");
          if (!title.empty()) output->Add("r", before)->Add("t")->SetText(title, true);
          previous_initial = std::move(initial);
        }
      }
      if (run_in && key.size() > 1) {
        output->Add("r", before)->Add("t")->SetText(key.size() > previous_depth ? ": " : "; ", true);
      } else line("Index" + base::NumberToString(key.size()));
      previous_depth = key.size();
      auto* heading = output->Add("r", before);
      if (!run_in) for (size_t depth = 1; depth < key.size(); ++depth) heading->Add("tab");
      heading->Add("t")->SetText(entry.title, true);
      for (size_t n = 0; n < entry.pages.size(); ++n) {
        const auto& page = entry.pages[n];
        const auto& delimiter = page.cross_reference ? cross_separator : n ? list_separator : separator;
        output->Add("r", before)->Add("t")->SetText(delimiter, true);
        auto* run = output->Add("r", before);
        if (page.bold || page.italic) {
          auto* props = run->Add("rPr");
          if (page.bold) props->Add("b");
          if (page.italic) props->Add("i");
        }
        auto text = base::UTF16ToUTF8(page.labels.first);
        if (!page.labels.second.empty()) text += range_separator + base::UTF16ToUTF8(page.labels.second);
        run->Add("t")->SetText(text);
      }
    }
    if (section && output != first_paragraph) {
      auto* props = output->First(W, "pPr");
      props->Insert(section->parent->Take(section), props->First(W, "pPrChange"));
    }
    if (column_count && !SetIndexColumns(body, first_paragraph, output, column_count)) return false;
  }
  model.modified.insert(model.package->main);
  return true;
}

// Keep the enclosing run and its formatting when an edited piece gains or loses soft breaks.
void WriteControlText(Node* leaf, std::string_view text, bool multiline) {
  if (!multiline || (leaf->Is(W, "t") && !text.contains('\n'))) {
    if (leaf->Value() != text) leaf->SetText(std::string(text), true);
    return;
  }
  if (!leaf->Is(W, "t") && text == "\n") return;
  auto* run = leaf->parent.get();
  for (;;) {
    const auto at = text.find('\n');
    if (at != 0 && !text.empty()) run->Add("t", leaf)->SetText(std::string(text.substr(0, at)), true);
    if (at == text.npos) break;
    run->Add("br", leaf);
    text.remove_prefix(at + 1);
  }
  run->Take(leaf);
}

bool WriteCheckboxes(Model& model, const std::map<size_t, WordCheckboxValue>& changes, bool refresh_cache = false) {
  for (const auto& [id, value] : changes) {
    if (id >= model.form_bindings.size()) return false;
    const auto& field = model.doc->checkboxes[id];
    if (!refresh_cache && !field.Allows(value, model.doc->filling_forms)) {
      if (!field.choices || field.choices->mapping_group == SIZE_MAX ||
          !field.Allows(value, model.doc->filling_forms, true)) return false;
      const auto& peers = model.doc->mapped_forms.at(field.choices->mapping_group);
      if (!std::ranges::any_of(peers, [&](size_t peer) {
            auto change = changes.find(peer);
            return peer != id && change != changes.end() && model.doc->checkboxes[peer].CanFill(model.doc->filling_forms) &&
                   change->second.mapped_text == value.mapped_text;
          })) return false;
      auto expected = field.current;
      if (!field.choices->ReadMappedText(value.mapped_text, expected) || expected.text != value.text ||
          expected.selection != value.selection || expected.checked != value.checked || expected.FullDate() != value.FullDate()) return false;
    }
    auto& binding = model.form_bindings[id];
    auto* data = binding.properties.get();
    const auto& choices = model.doc->checkboxes[id].choices;
    if (!refresh_cache && binding.mapped) {
      auto& target = *binding.mapped;
      if (target.Value() != value.mapped_text) {
        if (target.attribute.empty()) target.element->SetText(value.mapped_text);
        else target.element->SetAttr(target.attribute, value.mapped_text, target.uri);
        model.modified.insert(target.part);
      }
    }
    if (choices) {
      if (choices->dropdown || choices->text_input) {
        if (!binding.end) return false;
        if (choices->content_list) {
          auto* properties = data->parent.get();
          const bool restore_placeholder = !value.unwrapped && value.text.empty() &&
              value.selection == choices->ItemCount() && !choices->placeholder.empty();
          if (auto* placeholder = First(properties, W, "showingPlcHdr"); placeholder && !restore_placeholder) {
            properties->Take(placeholder);
            for (auto* leaf : binding.text) {
              auto* props = leaf->parent->First(W, "rPr");
              auto* style = First(props, W, "rStyle");
              if (style && Val(style) == "PlaceholderText") props->Take(style);
            }
          }
          if (restore_placeholder) {
            if (binding.text.empty()) binding.text.push_back(binding.end->Add("r")->Add("t"));
            SetWordValue(Property(properties, "showingPlcHdr", " dataBinding temporary id tag comboBox date text "), "1");
            for (auto* leaf : binding.text)
              WriteControlText(leaf, leaf == binding.text.front() ? base::UTF16ToUTF8(choices->placeholder) : "", choices->multiline);
            std::erase_if(data->attrs, [](const auto& attr) {
              return Namespace(attr.uri) == W && (attr.name.substr(attr.name.rfind(':') + 1) == "lastValue" ||
                  attr.name.substr(attr.name.rfind(':') + 1) == "fullDate");
            });
            model.modified.insert(model.package->main);
            continue;
          }
          const auto saved = value.selection < choices->ItemCount() ? choices->item_values[value.selection] :
                                                                     base::UTF16ToUTF8(value.text);
          if (choices->date_picker) {
            if (value.iso_date.empty()) {
              std::erase_if(data->attrs, [](const auto& attr) {
                return Namespace(attr.uri) == W && attr.name.substr(attr.name.rfind(':') + 1) == "fullDate";
              });
            } else SetWordAttribute(data, "fullDate", value.FullDate());
          } else if (choices->dropdown) SetWordAttribute(data, "lastValue", saved);
        } else if (choices->dropdown) {
          auto* list = data->First(W, "ddList");
          if (!list) return false;
          SetWordValue(Property(list, "result", " default listEntry "), base::NumberToString(value.selection));
        }
        const auto& text = choices->text_input || binding.mapped ? value.text : choices->labels[value.selection];
        std::string utf8;
        if (!base::UTF16ToUTF8(text.data(), text.size(), &utf8)) return false;
        if (choices->text_input && std::ranges::any_of(text, [&](char16_t c) {
              return (c < 32 && !(choices->multiline && c == u'\n')) || c == 0xfffe || c == 0xffff;
            })) return false;
        if (binding.text.empty()) {
          if (choices->content_list || binding.end->Is(W, "fldSimple")) binding.text.push_back(binding.end->Add("r")->Add("t"));
          else {
            auto* run = binding.end->parent.get();
            if (!run || !run->Is(W, "r")) return false;
            if (binding.missing_separator) SetWordAttribute(run->Add("fldChar", binding.end), "fldCharType", "separate");
            binding.text.push_back(run->Add("t", binding.end));
          }
        }
        if (choices->text_input && !value.run_ends.empty()) {
          if (value.run_ends.size() != binding.text.size() || value.run_ends.back() != text.size()) return false;
          size_t start = 0;
          for (size_t i = 0; i < binding.text.size(); ++i) {
            const size_t end = value.run_ends[i];
            if (end < start || end > text.size()) return false;
            const auto part = base::UTF16ToUTF8(std::u16string_view(text).substr(start, end - start));
            WriteControlText(binding.text[i], part, choices->multiline);
            start = end;
          }
        } else {
          for (auto* leaf : binding.text) WriteControlText(leaf, leaf == binding.text.front() ? utf8 : "", choices->multiline);
        }
        if (value.unwrapped && choices->temporary) {
          auto* control = data->parent->parent.get();
          auto* content = control->First(W, "sdtContent");
          auto* parent = control->parent.get();
          if (!content || !parent) return false;
          for (auto& child : content->children) parent->Insert(std::move(child), control);
          content->children.clear();
          model.removed_form_controls.push_back(parent->Take(control));
        }
      } else {
        if (binding.text.size() != 1) return false;
        const bool state = value.value();
        WriteContentCheckbox(data, binding.text.front(), state, choices->labels[state].front(), choices->fonts[state]);
      }
      model.modified.insert(model.package->main);
      continue;
    }
    auto* box = data->First(W, "checkBox");
    const auto& old = model.doc->checkboxes[id].original;
    if (value.enabled != old.enabled) {
      auto* enabled = Property(data, "enabled", " calcOnExit entryMacro exitMacro helpText statusText checkBox ddList textInput ");
      SetWordValue(enabled, value.enabled ? "1" : "0");
    }
    if (value.default_checked != old.default_checked) {
      auto* initial = Property(box, "default", " checked ");
      SetWordValue(initial, value.default_checked ? "1" : "0");
    }
    if (value.checked != old.checked) {
      auto* checked = box->First(W, "checked");
      if (!checked) checked = box->Add("checked");
      SetWordValue(checked, *value.checked ? "1" : "0");
    }
    model.modified.insert(model.package->main);
  }
  return true;
}

Node* EnsureWordSettings(Model& model, Node* root, Node* settings) {
  if (!settings) {
    const auto dir = model.package->main.substr(0, model.package->main.rfind('/') + 1);
    std::string path = dir + "settings.xml";
    for (int suffix = 1; !model.package->FindPart(path).empty(); ++suffix)
      path = dir + "settings" + base::NumberToString(suffix) + ".xml";
    if (!model.package->AddPart(path, "<w:settings xmlns:w=\"" + root->uri + "\"/>",
          "application/vnd.openxmlformats-officedocument.wordprocessingml.settings+xml") ||
        EnsureWordRelationship(model, root, "settings", path).empty()) return nullptr;
    model.modified.insert("[Content_Types].xml");
    settings = model.package->Part(path);
    if (!settings) return nullptr;
  }
  return settings;
}

bool WriteFormsProtection(Model& model, Node* root, Node* settings, Node* protection, bool enabled) {
  if (!model.doc->can_change_forms_protection || enabled == model.doc->filling_forms) return false;
  settings = EnsureWordSettings(model, root, settings);
  if (!settings) return false;
  if (enabled) {
    Node* before = nullptr;
    constexpr std::string_view preceding = " writeProtection view zoom removePersonalInformation removeDateAndTime doNotDisplayPageBoundaries displayBackgroundShape printPostScriptOverText printFractionalCharacterWidth printFormsData embedTrueTypeFonts embedSystemFonts saveSubsetFonts saveFormsData mirrorMargins alignBordersAndEdges bordersDoNotSurroundHeader bordersDoNotSurroundFooter gutterAtTop hideSpellingErrors hideGrammaticalErrors activeWritingStyle proofState formsDesign attachedTemplate linkStyles stylePaneFormatFilter stylePaneSortMethod documentType mailMerge revisionView trackRevisions doNotTrackMoves doNotTrackFormatting ";
    for (const auto& child : settings->children)
      if (Namespace(child->uri) == W && !preceding.contains(" " + std::string(child->Local()) + " ")) { before = child.get(); break; }
    auto* restriction = protection ? protection : settings->Add("documentProtection", before);
    SetWordAttribute(restriction, "edit", "forms");
    SetWordAttribute(restriction, "enforcement", "1");
  } else {
    settings->Take(protection);
  }
  model.modified.insert(Related(model.links, "settings")->target);
  return true;
}
}  // namespace

bool SupportsWordShapeChoice(Node& choice) {
  auto* drawing = OnlyShapeElement(&choice);
  if (!drawing || !drawing->Is(W, "drawing")) return false;
  auto* anchor = DrawingChild(drawing, "anchor", kWp, kStrictWp);
  if (!anchor || OnlyShapeElement(drawing) != anchor || !DrawingChild(anchor, "wrapNone", anchor->uri) ||
      (!anchor->Attr("simplePos").empty() && On(anchor->Attr("simplePos")))) return false;
  auto* hor = DrawingChild(anchor, "positionH", anchor->uri);
  auto* ver = DrawingChild(anchor, "positionV", anchor->uri);
  auto h = Attr(hor, "relativeFrom"), v = Attr(ver, "relativeFrom");
  if ((h != "column" && h != "margin" && h != "page") || (v != "paragraph" && v != "margin" && v != "page") ||
      !DrawingChild(hor, "posOffset", anchor->uri) || !DrawingChild(ver, "posOffset", anchor->uri)) return false;
  auto* data = First(First(anchor, A, "graphic"), A, "graphicData");
  auto* root = OnlyShapeElement(data);
  return root && SupportedShape(root);
}

// Moving XML children out of a revision or paragraph must retain locally
// declared prefixes, including those used by markup-compatibility attributes.
void InheritWordNamespaces(Node& child, const Node& wrapper) {
  if (child.name.empty() || child.name.starts_with('#') || child.name.starts_with('?')) return;
  for (const auto& attr : wrapper.attrs)
    if (attr.uri == "http://www.w3.org/2000/xmlns/" &&
        !std::ranges::any_of(child.attrs, [&](const auto& a) { return a.name == attr.name; }))
      child.SetAttr(attr.name, attr.value, attr.uri);
}

void RecordRevision(Node* change, Node* content, WordRevision::Kind kind, std::vector<WordRevision>& list) {
  auto id = Val(change, "id");
  if (id.empty()) return;
  WordRevision rev{kind, std::move(id), base::UTF8ToUTF16(Val(change, "author")), {}};
  std::vector<Node*> pending{content};
  while (!pending.empty() && rev.excerpt.size() < 64) {
    Node* node = pending.back();
    pending.pop_back();
    if (node->Is(W, "t") || node->Is(W, "delText")) {
      rev.excerpt += base::UTF8ToUTF16(node->Value()).substr(0, 64 - rev.excerpt.size());
    } else {
      for (auto it = node->children.rbegin(); it != node->children.rend(); ++it) pending.push_back(it->get());
    }
  }
  list.push_back(std::move(rev));
}

// Remove grid tracks only when the same track disappears in every row.
void ReviewCellGrid(Node* table, bool insertion, const std::optional<std::string>& id) {
  auto* grid = table->First(W, "tblGrid");
  if (!grid) return;
  auto columns = grid->All(W, "gridCol");
  auto rows = table->All(W, "tr");
  if (columns.empty() || rows.empty()) return;
  std::vector<bool> removed(columns.size(), true);
  for (auto* row : rows) {
    auto* props = row->First(W, "trPr");
    size_t pos = Units(Val(First(props, W, "gridBefore")), 1, 0, 0, 65535);
    if (pos > columns.size()) return;
    std::fill(removed.begin(), removed.begin() + pos, false);
    for (auto* cell : WordRowCells(row)) {
      auto* tc = cell->First(W, "tcPr");
      size_t end = pos + Units(Val(First(tc, W, "gridSpan")), 1, 1, 1, 65535);
      if (end > columns.size()) return;
      auto* mark = First(tc, W, insertion ? "cellIns" : "cellDel");
      if (!mark || (id && Val(mark, "id") != *id))
        std::fill(removed.begin() + pos, removed.begin() + end, false);
      pos = end;
    }
    if (pos + Units(Val(First(props, W, "gridAfter")), 1, 0, 0, 65535) != columns.size()) return;
    std::fill(removed.begin() + pos, removed.end(), false);
    if (std::ranges::none_of(removed, [](bool value) { return value; })) return;
  }
  for (size_t i = 0; i < columns.size(); ++i) if (removed[i]) grid->Take(columns[i]);
}

bool ReviewCellMerges(Node* body, std::optional<bool> accept, const std::optional<std::string>& id,
                      std::vector<WordRevision>& revisions) {
  bool found = false;
  std::vector<Node*> pending{body};
  while (!pending.empty()) {
    auto* node = pending.back();
    pending.pop_back();
    if (node->Is(W, "txbxContent") || node->Is(W, "moveFrom") || node->Local().ends_with("Change")) continue;
    if (node->Is(W, "tcPr") && node->parent && node->parent->Is(W, "tc")) {
      auto* mark = node->First(W, "cellMerge");
      if (mark && (!id || Val(mark, "id") == *id)) {
        found = true;
        if (!accept) RecordRevision(mark, node->parent, WordRevision::kCellMerge, revisions);
        else {
          const auto state = Val(mark, *accept ? "vMerge" : "vMergeOrig");
          if (state != "cont" && state != "rest" && !state.empty()) return false;
          auto* merge = node->First(W, "vMerge");
          if (state.empty()) { if (merge) node->Take(merge); }
          else SetWordValue(merge ? merge : Property(node, "vMerge", " tcBorders shd noWrap tcMar textDirection tcFitText vAlign hideMark cellIns cellDel cellMerge tcPrChange "),
                            state == "rest" ? "restart" : "continue");
          node->Take(mark);
        }
      }
    }
    for (const auto& item : node->children) pending.push_back(item.get());
  }
  return found;
}

bool ReviewTextRevisions(Node* body, bool insertion, std::optional<bool> accept,
                        const std::optional<std::string>& id, std::optional<WordRevision::Kind> kind, std::vector<WordRevision>& list) {
  bool found = false;
  struct Visit { Node* node; bool restore_deleted_text; };
  std::vector<Visit> pending{{body, false}};
  std::set<Node*> joins, changed_tables, changed_rows;
  const bool keep_content = accept && *accept == insertion;
  while (!pending.empty()) {
    auto [node, restore_deleted_text] = pending.back();
    pending.pop_back();
    if (restore_deleted_text && (node->Is(W, "delText") || node->Is(W, "delInstrText")))
      node->name.replace(node->name.rfind(':') + 1, std::string::npos, node->Is(W, "delText") ? "t" : "instrText");
    if (node->Is(W, "moveFrom") || node->Is(W, "txbxContent") ||
        (Namespace(node->uri) == W && node->Local().ends_with("Change"))) continue;
    auto* parent = node->parent.get();
    const auto cell_kind = insertion ? WordRevision::kInsertCell : WordRevision::kDeleteCell;
    if ((!id || kind == cell_kind) && accept && !keep_content && node->Is(W, "tbl"))
      ReviewCellGrid(node, insertion, id);
    if ((!id || kind == cell_kind) && node->Is(W, "tc") && parent && parent->Is(W, "tr")) {
      auto* props = node->First(W, "tcPr");
      auto* mark = First(props, W, insertion ? "cellIns" : "cellDel");
      if (mark && (!id || Val(mark, "id") == *id)) {
        found = true;
        if (!accept) RecordRevision(mark, node, cell_kind, list);
        else if (keep_content) props->Take(mark);
        else {
          parent->Take(node);
          if (parent->parent && parent->parent->Is(W, "tbl") &&
              std::ranges::all_of(parent->children, [](const auto& part) {
                return part->name.empty() || part->Is(W, "trPr") || part->Is(W, "tblPrEx");
              })) {
            auto* table = parent->parent.get();
            // Other row properties already queued for traversal still belong to the row.
            changed_rows.insert(parent);
            changed_tables.insert(table);
          }
          continue;
        }
      }
    }
    if (node->Is(W, "tr") && parent && parent->Is(W, "tbl") &&
        (!id || kind == (insertion ? WordRevision::kInsertRow : WordRevision::kDeleteRow))) {
      auto* properties = node->First(W, "trPr");
      auto* mark = First(properties, W, insertion ? "ins" : "del");
      if (mark && (!id || Val(mark, "id") == *id)) {
        found = true;
        if (!accept) RecordRevision(mark, node, insertion ? WordRevision::kInsertRow : WordRevision::kDeleteRow, list);
        else if (keep_content) properties->Take(mark);
        else {
          changed_tables.insert(parent);
          parent->Take(node);
          continue;
        }
      }
    }
    if ((!id || kind == (insertion ? WordRevision::kInsert : WordRevision::kDelete)) && node->Is(W, insertion ? "ins" : "del") && parent) {
      const bool mark = parent->Is(W, "rPr") && parent->parent && parent->parent->Is(W, "pPr") &&
          parent->parent->parent && parent->parent->parent->Is(W, "p");
      // The same names also mark table-row revisions and math control properties.
      const bool inline_change = parent->Is(W, "p") || parent->Is(W, "hyperlink") ||
          parent->Is(W, "ins") || parent->Is(W, "del") || parent->Is(W, "sdtContent") ||
          parent->Is(W, "smartTag") || parent->Is(W, "customXml") || parent->Is(W, "fldSimple") ||
          parent->Is(W, "moveTo") || parent->Is(W, "dir") || parent->Is(W, "bdo");
      if ((mark || inline_change) && (!id || Val(node, "id") == *id)) {
        found = true;
        if (!accept) {
          RecordRevision(node, mark ? parent->parent->parent.get() : node,
                         insertion ? WordRevision::kInsert : WordRevision::kDelete, list);
        } else {
          auto* before = node->Next();
          auto revision = parent->Take(node);
          if (mark && !keep_content) joins.insert(parent->parent->parent.get());
          if (!mark && keep_content) {
            for (auto& part : revision->children) {
              InheritWordNamespaces(*part, *revision);
              pending.push_back({parent->Insert(std::move(part), before), !insertion || restore_deleted_text});
            }
          }
          continue;
        }
      }
    }
    for (auto it = node->children.rbegin(); it != node->children.rend(); ++it)
      pending.push_back({it->get(), restore_deleted_text});
  }
  // The surviving paragraph mark supplies the merged paragraph's properties.
  // Move a whole chain at once. Whitespace and range markers between the
  // source paragraphs retain their position relative to the surrounding runs.
  std::set<Node*> owners;
  for (auto* paragraph : joins) owners.insert(paragraph->parent.get());
  for (auto* owner : owners) {
    std::vector<std::unique_ptr<Node>> kept;
    auto& siblings = owner->children;
    for (size_t i = 0; i < siblings.size();) {
      size_t end = i;
      while (joins.contains(siblings[end].get())) {
        size_t next = end + 1;
        while (next < siblings.size()) {
          auto& item = *siblings[next];
          if (!(item.name.empty() || item.name.starts_with('#') || item.name.starts_with('?') ||
                item.Is(W, "bookmarkStart") || item.Is(W, "bookmarkEnd") ||
                item.Is(W, "commentRangeStart") || item.Is(W, "commentRangeEnd"))) break;
          ++next;
        }
        if (next == siblings.size() || !siblings[next]->Is(W, "p")) break;
        end = next;
      }
      if (end != i) {
        auto* target = siblings[end].get();
        std::vector<std::unique_ptr<Node>> content;
        if (auto* props = target->First(W, "pPr")) content.push_back(target->Take(props));
        for (; i < end; ++i) {
          if (siblings[i]->Is(W, "p")) {
            for (auto& part : siblings[i]->children) {
              if (part->Is(W, "pPr")) continue;
              InheritWordNamespaces(*part, *siblings[i]);
              part->parent = target;
              content.push_back(std::move(part));
            }
          } else {
            siblings[i]->parent = target;
            content.push_back(std::move(siblings[i]));
          }
        }
        for (auto& part : target->children) content.push_back(std::move(part));
        target->children = std::move(content);
        for (auto& part : target->children) part->parent = target;
      }
      kept.push_back(std::move(siblings[i++]));
    }
    siblings = std::move(kept);
  }
  for (auto* row : changed_rows) row->parent->Take(row);
  for (auto* table : changed_tables) {
    if (!std::ranges::all_of(table->children, [](const auto& child) {
      return child->name.empty() || child->Is(W, "tblPr") || child->Is(W, "tblGrid");
    })) continue;
    auto* container = table->parent.get();
    container->Take(table);
    if ((container->Is(W, "body") || container->Is(W, "tc")) && !container->First(W, "p") && !container->First(W, "tbl"))
      container->Add("p", container->First(W, "sectPr"));
  }
  return found;
}

bool ReviewWordFormatting(Node* body, bool paragraph, std::optional<bool> accept,
                          const std::optional<std::string>& id, std::vector<WordRevision>& list) {
  std::vector<Node*> pending{body};
  bool found = false;
  while (!pending.empty()) {
    auto* node = pending.back();
    pending.pop_back();
    if (node->Is(W, "pPrChange") || node->Is(W, "rPrChange")) continue;
    Node* change = nullptr;
    if (paragraph && node->Is(W, "pPr") && node->parent && node->parent->Is(W, "p"))
      change = node->First(W, "pPrChange");
    if (!paragraph && node->Is(W, "rPr") && node->parent && (node->parent->Is(W, "r") || node->parent->Is(W, "pPr")))
      change = node->First(W, "rPrChange");
    auto* previous = First(change, W, paragraph ? "pPr" : "rPr");
    if (!previous || (id && Val(change, "id") != *id)) {
      for (const auto& child : node->children) pending.push_back(child.get());
      continue;
    }
    found = true;
    if (!accept) {
      RecordRevision(change, node->parent, paragraph ? WordRevision::kParagraphFormat : WordRevision::kRunFormat, list);
      for (const auto& child : node->children) pending.push_back(child.get());
      continue;
    }
    auto history = node->Take(change);
    if (*accept) continue;
    auto revision_mark = [&](const Node& child) {
      if (paragraph) return child.Is(W, "rPr") || child.Is(W, "sectPr");
      return child.Is(W, "ins") || child.Is(W, "del") || child.Is(W, "moveFrom") || child.Is(W, "moveTo");
    };
    std::erase_if(node->children, [&](const auto& child) { return !revision_mark(*child); });
    Node* before = paragraph && !node->children.empty() ? node->children.front().get() : nullptr;
    for (auto& child : previous->children) {
      if (revision_mark(*child)) continue;
      InheritWordNamespaces(*child, *previous);
      InheritWordNamespaces(*child, *history);
      node->Insert(std::move(child), before);
    }
  }
  return found;
}

bool ReviewSections(Node* body, std::optional<bool> accept, const std::optional<std::string>& id,
                    std::vector<WordRevision>& revisions) {
  std::vector<Node*> pending{body};
  bool found = false;
  while (!pending.empty()) {
    auto* section = pending.back();
    pending.pop_back();
    if (!section->Is(W, "sectPr")) {
      if (!section->Local().ends_with("Change"))
        for (const auto& child : section->children) pending.push_back(child.get());
      continue;
    }
    auto* change = section->First(W, "sectPrChange");
    auto* previous = First(change, W, "sectPr");
    if (!previous || (id && Val(change, "id") != *id)) continue;
    found = true;
    if (!accept) {
      RecordRevision(change, section, WordRevision::kSectionFormat, revisions);
      continue;
    }
    auto history = section->Take(change);
    if (*accept) continue;
    // Word overlays the saved properties on the current section. Keep references
    // and other properties omitted from a partial history.
    constexpr std::string_view order = " headerReference footerReference footnotePr endnotePr type pgSz pgMar paperSrc pgBorders lnNumType pgNumType cols formProt vAlign noEndnote titlePg textDirection bidi rtlGutter docGrid printerSettings ";
    auto rank = [&](const Node& n) { return order.find(" " + std::string(n.Local()) + " "); };
    for (auto& child : previous->children) {
      if (Namespace(child->uri) != W || child->Is(W, "sectPrChange") ||
          child->Is(W, "headerReference") || child->Is(W, "footerReference")) continue;
      if (auto* current = section->First(W, child->Local())) section->Take(current);
      Node* before = nullptr;
      for (const auto& item : section->children)
        if (rank(*item) > rank(*child)) { before = item.get(); break; }
      InheritWordNamespaces(*child, *previous);
      InheritWordNamespaces(*child, *history);
      section->Insert(std::move(child), before);
    }
  }
  return found;
}

void ProjectReviewMarks(Node* body, bool original) {
  enum Mark { kNone, kInsertion, kDeletion, kFormatting };
  std::vector<std::pair<Node*, Mark>> pending{{body, kNone}};
  while (!pending.empty()) {
    auto [node, mark] = pending.back();
    pending.pop_back();
    if (Namespace(node->uri) != W || node->Local().ends_with("Change")) continue;
    auto rename = [](Node* element, const char* local) {
      element->name.replace(element->name.rfind(':') + 1, std::string::npos, local);
    };
    if (node->Is(W, "p")) {
      auto* props = First(node->First(W, "pPr"), W, "rPr");
      for (const auto* name : {"ins", "del", "moveFrom", "moveTo"}) {
        auto* change = First(props, W, name);
        if (!change) continue;
        const bool inserted = change->Is(W, "ins") || change->Is(W, "moveTo");
        if (original) rename(change, inserted ? "ins" : "del");
        else {
          auto* run = node->Add("r");
          auto* fmt = run->Add("rPr");
          SetWordValue(fmt->Add("color"), inserted ? "175AA6" : "AA2222");
          SetWordValue(fmt->Add(inserted ? "u" : "strike"), inserted ? "single" : "1");
          run->Add("t")->SetText("¶");
          props->Take(change);
        }
      }
    }
    if (node->Is(W, "moveFrom") || node->Is(W, "moveTo")) {
      const bool from = node->Is(W, "moveFrom");
      if (original) {
        if (!from) { node->parent->Take(node); continue; }
        rename(node, "moveTo");
        mark = kDeletion;
      } else {
        rename(node, from ? "del" : "ins");
      }
    }
    if (original) {
      if (mark == kDeletion && node->Is(W, "delText")) rename(node, "t");
      for (const auto& child : node->children) pending.emplace_back(child.get(), mark);
      continue;
    }
    if (node->Is(W, "tr")) {
      auto* props = node->First(W, "trPr");
      if (auto* deleted = First(props, W, "del")) { props->Take(deleted); mark = kDeletion; }
      else if (First(props, W, "ins")) mark = kInsertion;
    } else if (node->Is(W, "tc")) {
      auto* props = node->First(W, "tcPr");
      if (auto* deleted = First(props, W, "cellDel")) { props->Take(deleted); mark = kDeletion; }
      else if (First(props, W, "cellIns")) mark = kInsertion;
      else if (First(props, W, "cellMerge")) mark = kFormatting;
    } else if (node->Is(W, "ins")) mark = kInsertion;
    else if (node->Is(W, "del") && node->parent && !node->parent->Is(W, "rPr")) {
      rename(node, "ins");
      mark = kDeletion;
    } else if (node->Is(W, "delText")) rename(node, "t");
    else if (node->Is(W, "p") && First(node->First(W, "pPr"), W, "pPrChange") && mark == kNone) mark = kFormatting;
    if (node->Is(W, "r")) {
      if (mark == kDeletion) std::erase_if(node->children, [](const auto& part) {
        return part->Is(W, "fldChar") || part->Is(W, "instrText") || part->Is(W, "delInstrText");
      });
      auto* props = node->First(W, "rPr");
      if (mark == kNone && First(props, W, "rPrChange")) mark = kFormatting;
      if (mark != kNone) {
        if (!props) props = node->Add("rPr", node->children.empty() ? nullptr : node->children.front().get());
        auto* color = Property(props, "color", "");
        std::erase_if(color->attrs, [](const auto& a) { return a.name.ends_with("themeColor"); });
        SetWordValue(color, mark == kDeletion ? "AA2222" : mark == kInsertion ? "175AA6" : "714394");
        if (mark == kDeletion) SetWordValue(Property(props, "strike", ""), "1");
        if (mark == kInsertion) SetWordValue(Property(props, "u", ""), "single");
      }
    }
    for (const auto& child : node->children) pending.emplace_back(child.get(), mark);
  }
}

namespace {
bool WriteWordStatistics(Model& model, const WordStatistics& counts, bool strict) {
  auto& package = *model.package;
  Relationships links;
  if (!package.ReadLinks("", links)) return false;
  const auto* existing = Related(links, "extended-properties");
  if (!existing) existing = Related(links, "extendedProperties");
  constexpr char transitional_ns[] = "http://schemas.openxmlformats.org/officeDocument/2006/extended-properties";
  constexpr char strict_ns[] = "http://purl.oclc.org/ooxml/officeDocument/extendedProperties";
  std::string path;
  if (existing) path = existing->target;
  else {
    const std::string base_uri = strict ? "http://purl.oclc.org/ooxml/officeDocument/" :
        "http://schemas.openxmlformats.org/officeDocument/2006/";
    path = "docProps/app.xml";
    for (unsigned n = 1; !package.FindPart(path).empty(); ++n)
      path = "docProps/app" + base::NumberToString(n) + ".xml";
    if (!package.AddPart(path, std::string("<Properties xmlns=\"") + (strict ? strict_ns : transitional_ns) + "\"/>",
                         "application/vnd.openxmlformats-officedocument.extended-properties+xml")) return false;
    auto rels = package.RelationshipPart("");
    auto* root = package.Part(rels);
    if (!root) return false;
    auto* entry = root->Add("Relationship");
    std::string id = "rIdCrOfficeStatistics";
    while (links.contains(id)) id += '_';
    entry->SetAttr("Id", id);
    entry->SetAttr("Type", base_uri + (strict ? "relationships/extendedProperties" : "relationships/extended-properties"));
    entry->SetAttr("Target", path);
    model.modified.insert(rels);
    model.modified.insert("[Content_Types].xml");
  }
  auto* root = package.Part(path);
  if (!root || root->Local() != "Properties" || (root->uri != strict_ns && root->uri != transitional_ns)) return false;
  for (auto [name, count] : {std::pair{"Words", counts.words}, {"Characters", counts.characters},
                             {"CharactersWithSpaces", counts.with_spaces}}) {
    Node* node = nullptr;
    for (const auto& child : root->children)
      if (child->uri == root->uri && child->Local() == name) { node = child.get(); break; }
    if (!node) node = root->Add(name);
    node->SetText(base::NumberToString(count));
  }
  model.modified.insert(path);
  return true;
}

bool WriteWordSaveTime(Model& model, base::Time instant) {
  constexpr char role[] = "http://schemas.openxmlformats.org/package/2006/relationships/metadata/core-properties";
  constexpr char core[] = "http://schemas.openxmlformats.org/package/2006/metadata/core-properties";
  constexpr char terms[] = "http://purl.org/dc/terms/";
  Relationships links;
  auto& package = *model.package;
  if (!package.ReadLinks("", links)) return false;
  std::string path;
  for (const auto& [id, rel] : links)
    if (!rel.external && rel.type == role) { path = rel.target; break; }
  if (path.empty()) {
    path = "docProps/core.xml";
    for (int suffix = 1; !package.FindPart(path).empty(); ++suffix)
      path = "docProps/core" + base::NumberToString(suffix) + ".xml";
    if (!package.AddPart(path, std::string("<cp:coreProperties xmlns:cp=\"") + core + "\"/>",
                         "application/vnd.openxmlformats-package.core-properties+xml")) return false;
    const auto rels = package.RelationshipPart("");
    auto* root = package.Part(rels);
    if (!root) return false;
    auto* rel = root->Add("Relationship");
    std::string id = "rIdCrOfficeCore";
    while (links.contains(id)) id += '_';
    rel->SetAttr("Id", id);
    rel->SetAttr("Type", role);
    rel->SetAttr("Target", path);
    model.modified.insert(rels);
    model.modified.insert("[Content_Types].xml");
  }
  auto* root = package.Part(path);
  if (!root || root->uri != core || root->Local() != "coreProperties") return false;
  Node* revision = nullptr;
  for (const auto& node : root->children)
    if (node->uri == core && node->Local() == "revision") { revision = node.get(); break; }
  uint64_t previous = 0;
  if (!revision || base::StringToUint64(revision->Value(), &previous)) {
    previous = std::max(previous, model.doc->word_revision.value_or(0));
    if (previous < std::numeric_limits<uint64_t>::max()) ++previous;
    if (!revision) revision = root->Add("revision");
    revision->SetText(base::NumberToString(previous));
    model.doc->word_revision = previous;
  }
  Node* stamp = nullptr;
  for (const auto& node : root->children)
    if (node->uri == terms && node->Local() == "modified") { stamp = node.get(); break; }
  if (!stamp) {
    stamp = root->Add("modified");
    stamp->name = "dcterms:modified";
    stamp->uri = terms;
    stamp->SetAttr("xmlns:dcterms", terms);
    stamp->SetAttr("xmlns:xsi", "http://www.w3.org/2001/XMLSchema-instance");
    stamp->SetAttr("xsi:type", "dcterms:W3CDTF", "http://www.w3.org/2001/XMLSchema-instance");
  }
  stamp->SetText(base::TimeFormatAsIso8601(instant));
  model.modified.insert(path);
  return true;
}
}  // namespace

bool Model::Word(Node* root, DocumentEdits& edits) {
  doc->imported_pictures = std::make_shared<PackageData>();
  if (edits.word_statistics && !WriteWordStatistics(*this, *edits.word_statistics, root->uri.starts_with("http://purl.oclc.org/"))) return false;
  if (!doc->last_word_save.is_null() && !WriteWordSaveTime(*this, doc->last_word_save)) return false;
  auto* body = root->First(W, "body");
  if (!body) return false;
  RestoreRepeatingSections(*this, body);
  doc->refresh_bound_controls = !package->signed_package && modified.contains(package->main);
  if (!saving) modified.erase(package->main);
  if (doc->original_preview) {
    ProjectReviewMarks(body, *doc->original_preview);
    if (*doc->original_preview) {
      std::vector<WordRevision> unused;
      ReviewSections(body, false, {}, unused);
      ReviewCellMerges(body, false, {}, unused);
      ReviewTextRevisions(body, true, false, {}, {}, unused);
      ReviewTextRevisions(body, false, false, {}, {}, unused);
      ReviewWordFormatting(body, true, false, {}, unused);
      ReviewWordFormatting(body, false, false, {}, unused);
    }
  }
  // A DOCX can omit the styles part. Resolve built-ins in memory until a
  // style edit actually needs a persistent definition and relationship.
  Node implicit_styles;
  implicit_styles.name = "w:styles";
  implicit_styles.uri = root->uri;
  Node* styles = &implicit_styles;
  if (auto* link = Related(links, "styles")) {
    styles = package->Part(link->target);
    if (!styles || !styles->Is(W, "styles") || !ContentType(*package, link->target, "wordprocessingml.styles"))
      return false;
  } else if (edits.paragraph_style || !edits.paragraph_style_edits.empty() || !edits.story_styles.empty()) {
    const auto dir = package->main.substr(0, package->main.rfind('/') + 1);
    auto path = dir + "styles.xml";
    for (int n = 1; !package->FindPart(path).empty(); ++n)
      path = dir + "styles" + base::NumberToString(n) + ".xml";
    if (!package->AddPart(path, "<w:styles xmlns:w=\"" + root->uri + "\"/>",
                          "application/vnd.openxmlformats-officedocument.wordprocessingml.styles+xml") ||
        EnsureWordRelationship(*this, root, "styles", path).empty()) return false;
    styles = package->Part(path);
    modified.insert(path);
    modified.insert("[Content_Types].xml");
  }
  int row = 0;
  bool editable = true;
  Node* settings = nullptr;
  if (auto* link = Related(links, "settings")) {
    settings = package->Part(link->target);
    if (!settings || !settings->Is(W, "settings") ||
        !ContentType(*package, link->target, "wordprocessingml.settings")) return false;
    if (auto* flag = settings->First(W, "doNotDisplayPageBoundaries")) doc->hide_word_page_space = On(Val(flag));
    if (auto* flag = settings->First(W, "doNotShadeFormData")) doc->shade_word_forms = !On(Val(flag));
    auto& grid = doc->drawing_grid;
    auto grid_value = [&](const char* name, int fallback, int min, int max) {
      return TwipUnits(Val(settings->First(W, name)), 1, fallback, min, max);
    };
    grid.x_spacing = grid_value("drawingGridHorizontalSpacing", 180, 0, 31680);
    grid.y_spacing = grid_value("drawingGridVerticalSpacing", 180, 0, 31680);
    grid.x_origin = grid_value("drawingGridHorizontalOrigin", 0, -31680, 31680);
    grid.y_origin = grid_value("drawingGridVerticalOrigin", 0, -31680, 31680);
    grid.x_every = Units(Val(settings->First(W, "displayHorizontalDrawingGridEvery")), 1, 1, 0, 32767);
    grid.y_every = Units(Val(settings->First(W, "displayVerticalDrawingGridEvery")), 1, 1, 0, 32767);
    if (auto* page_origin = settings->First(W, "doNotUseMarginsForDrawingGridOrigin"))
      grid.use_margins = !On(Val(page_origin));
    auto recommended = Val(settings->First(W, "writeProtection"), "recommended");
    doc->read_only_recommended = !recommended.empty() && On(recommended);
    auto enforced = Val(settings->First(W, "documentProtection"), "enforcement");
    auto* tracking = settings->First(W, "trackRevisions");
    doc->track_revisions = tracking && On(Val(tracking));
    auto* no_format = settings->First(W, "doNotTrackFormatting");
    doc->track_formatting = !no_format || !On(Val(no_format));
    editable = enforced.empty() || !On(enforced);
    auto* protection = settings->First(W, "documentProtection");
    doc->filling_forms = !editable && Val(protection, "edit") == "forms";
    auto formatting_lock = Val(protection, "formatting");
    if (!editable && Val(protection, "edit") == "trackedChanges" &&
        (formatting_lock.empty() || !On(formatting_lock))) {
      doc->track_revisions = true;
      editable = true;
    }
  }
  if (auto* update = First(settings, W, "updateFields"))
    doc->update_fields_on_open = !saving && editable && !doc->track_revisions && !package->signed_package && On(Val(update));
  doc->can_edit_word_charts = editable && !doc->track_revisions && !package->signed_package && !doc->opening_viewport;
  bind_form_fields = (editable || doc->filling_forms) && !doc->track_revisions && !package->signed_package && !doc->opening_viewport;
  auto* protection = First(settings, W, "documentProtection");
  if (!package->signed_package && !doc->opening_viewport &&
      (!protection || !On(Val(protection, "enforcement")) || Val(protection, "enforcement").empty())) {
    if (!edits.review_id || edits.accept_section_formatting) {
      bool found = ReviewSections(body, edits.accept_section_formatting, edits.review_id, doc->word_revisions);
      if (edits.accept_section_formatting && (!edits.review_id || !found)) return false;
      if (edits.accept_section_formatting) modified.insert(package->main);
    }
    if (!edits.review_id || edits.accept_cell_merge) {
      bool found = ReviewCellMerges(body, edits.accept_cell_merge, edits.review_id, doc->word_revisions);
      if (edits.accept_cell_merge && (!edits.review_id || !found)) return false;
      if (edits.accept_cell_merge) modified.insert(package->main);
    }
    doc->can_review_deletions = ReviewTextRevisions(body, false, edits.accept_deletions, edits.review_id, edits.review_kind, doc->word_revisions);
    doc->can_review_insertions = ReviewTextRevisions(body, true, edits.accept_insertions, edits.review_id, edits.review_kind, doc->word_revisions);
    doc->can_review_paragraph_formatting = ReviewWordFormatting(body, true, edits.accept_paragraph_formatting, edits.review_id, doc->word_revisions);
    doc->can_review_run_formatting = ReviewWordFormatting(body, false, edits.accept_run_formatting, edits.review_id, doc->word_revisions);
  }
  if ((edits.accept_section_formatting || edits.accept_cell_merge) && !modified.contains(package->main)) return false;
  if (!edits.review_id) {
    std::set<std::pair<WordRevision::Kind, std::string>> seen, ambiguous;
    for (const auto& revision : doc->word_revisions)
      if (!seen.emplace(revision.kind, revision.id).second) ambiguous.emplace(revision.kind, revision.id);
    std::erase_if(doc->word_revisions, [&](const WordRevision& rev) { return ambiguous.contains({rev.kind, rev.id}); });
    for (size_t i = 0; i < doc->word_revisions.size(); ++i) {
      const auto& rev = doc->word_revisions[i];
      review_index.emplace(std::pair{rev.kind, rev.id}, i);
    }
  }
  if (edits.accept_run_formatting) {
    if (!doc->can_review_run_formatting) return false;
    modified.insert(package->main);
  }
  if (edits.accept_insertions || edits.accept_deletions || edits.accept_paragraph_formatting) {
    if ((edits.accept_insertions && !doc->can_review_insertions) ||
        (edits.accept_deletions && !doc->can_review_deletions) ||
        (edits.accept_paragraph_formatting && !doc->can_review_paragraph_formatting)) return false;
    modified.insert(package->main);
  }
  // Only remove the simple, password-free protection this editor can author.
  const bool simple_protection = protection && Val(protection, "edit") == "forms" &&
      std::ranges::all_of(protection->attrs, [&](const Attribute& a) {
        const auto local = std::string_view(a.name).substr(a.name.find(':') + 1);
        return a.uri == "http://www.w3.org/2000/xmlns/" ||
               (a.uri == protection->uri && (local == "edit" || local == "enforcement"));
      });
  doc->can_change_forms_protection = bind_form_fields && (!protection || simple_protection);
  Node* theme = nullptr;
  if (auto* link = Related(links, "theme")) theme = package->Part(link->target);
  auto* defaults = First(First(First(styles, W, "docDefaults"), W, "rPrDefault"), W, "rPr");
  auto language = [&](std::string_view slot) {
    auto value = Val(First(settings, W, "themeFontLang"), slot);
    return value.empty() ? Val(First(defaults, W, "lang"), slot) : value;
  };
  auto related_part = [&](std::string_view role) -> Node* {
    const auto* link = Related(links, role);
    return link ? package->Part(link->target) : nullptr;
  };
  Node* extended_comments = nullptr;
  std::string extended_comments_path;
  const auto enforcement = Val(protection, "enforcement");
  doc->word_comments_protected = !enforcement.empty() && On(enforcement) && Val(protection, "edit") != "comments";
  const bool comments_writable = !package->signed_package && !doc->opening_viewport && !doc->word_comments_protected;
  for (const auto& [id, link] : links) {
    if (!link.external && link.type == "http://schemas.microsoft.com/office/2011/relationships/commentsExtended") {
      extended_comments_path = link.target;
      extended_comments = package->Part(link.target);
      const std::string ns = "http://schemas.microsoft.com/office/word/2012/wordml";
      std::map<std::string, Node*> records;
      if (!edits.comment_resolutions.empty()) {
        if (!comments_writable || !extended_comments || extended_comments->uri != ns ||
            extended_comments->Local() != "commentsEx") return false;
        for (const auto& child : extended_comments->children)
          if (child->uri == ns && child->Local() == "commentEx")
            records[base::ToUpperASCII(ExtensionAttribute(child.get(), ns, "paraId"))] = child.get();
      }
      for (const auto& [paragraph, done] : edits.comment_resolutions) {
        if (paragraph.empty()) return false;
        Node* record = records[paragraph];
        if (!record) record = extended_comments->Add("commentEx");
        // An element in a default namespace still needs qualified attributes.
        auto set = [&](const char* name, const std::string& value) {
          for (auto& attr : record->attrs)
            if (attr.uri == ns && std::string_view(attr.name).substr(attr.name.find(':') + 1) == name) {
              attr.value = value;
              return;
            }
          record->SetAttr("xmlns:crw15", ns, "http://www.w3.org/2000/xmlns/");
          record->SetAttr(std::string("crw15:") + name, value, ns);
        };
        set("paraId", paragraph);
        set("done", done ? "1" : "0");
        modified.insert(link.target);
      }
      break;
    }
  }
  if (!edits.comment_resolutions.empty() && !extended_comments) return false;
  auto word_theme = ReadTheme(theme, First(settings, W, "clrSchemeMapping"), language("eastAsia"), language("bidi"));
  if (!doc->original_preview.value_or(false)) {
    auto* parent = ReadCommentThreads(*this, related_part("comments"), extended_comments, comments_writable, word_theme,
                                     edits.comment_reply);
    if (edits.comment_reply && (!parent || !doc->word_comments.contains(edits.comment_reply->parent_id) ||
        !doc->word_comments.at(edits.comment_reply->parent_id)->front().can_reply ||
        doc->word_comments.at(edits.comment_reply->parent_id)->front().resolved || !AddWordCommentReply(*this, root, parent, extended_comments_path,
                                                                *edits.comment_reply))) return false;
  } else if (edits.comment_reply) return false;
  if (!edits.comment_edits.empty() && (!comments_writable || doc->original_preview.has_value() ||
      !ApplyWordThreadEdits(*this, root, extended_comments_path, edits.comment_edits, word_theme))) return false;
  if (!edits.comment_authors.empty()) {
    if (!comments_writable || doc->original_preview.has_value()) return false;
    const auto* link = Related(links, "comments");
    auto* comments = link ? package->Part(link->target) : nullptr;
    if (!comments || !comments->Is(W, "comments")) return false;
    std::set<std::string> updated;
    for (auto* comment : comments->All(W, "comment")) {
      const auto id = Val(comment, "id");
      const auto author = edits.comment_authors.find(id);
      if (author == edits.comment_authors.end()) continue;
      if (!doc->word_comments.contains(id) || !updated.insert(id).second) return false;
      SetWordAttribute(comment, "author", base::UTF16ToUTF8(author->second));
    }
    if (updated.size() != edits.comment_authors.size()) return false;
    modified.insert(link->target);
  }
  if (!edits.comment_resolutions.empty()) {
    std::set<std::string> resolvable;
    for (const auto& [id, thread] : doc->word_comments)
      if (!thread->empty() && thread->front().can_resolve) resolvable.insert(thread->front().paragraph_id);
    for (const auto& [paragraph, done] : edits.comment_resolutions)
      if (!resolvable.contains(paragraph)) return false;
  }
  if (auto* zoom = First(settings, W, "zoom")) {
    doc->word_zoom_mode = Val(zoom);
    std::string percent = Val(zoom, "percent");
    if (percent.ends_with('%')) percent.pop_back();
    double value;
    if (base::StringToDouble(percent, &value) && std::isfinite(value) && value > 0)
      doc->word_zoom_percent = base::ClampRound(std::clamp(value, 10., 500.));
  }
  if (auto* setting = First(settings, W, "noPunctuationKerning")) word_theme.no_punctuation_kerning = On(Val(setting));
  if (auto* show = First(settings, W, "displayBackgroundShape"); show && On(Val(show))) {
    auto* background = root->First(W, "background");
    doc->word_background = WordColor(background, Val(background, "color"), word_theme);
  }
  int compatibility = 12;
  if (auto* compat = First(settings, W, "compat")) {
    for (auto* setting : compat->All(W, "compatSetting")) {
      if (setting->Attr("uri", W) != "http://schemas.microsoft.com/office/word") continue;
      const auto name = setting->Attr("name", W);
      if (name == "compatibilityMode") compatibility = Units(Val(setting), 1, 12, 0, 65535);
      if (name == "enableOpenTypeFeatures") word_theme.open_type_features = !Val(setting).empty() && On(Val(setting));
    }
  }
  // Supply known built-ins to the style resolver. Persist a definition only
  // when the user applies it, so unrelated saves preserve the styles part.
  std::vector<Node*> latent_definitions;
  std::vector<std::unique_ptr<Node>> virtual_styles;
  {
    auto* latent = First(styles, W, "latentStyles");
    std::set<std::u16string> defined;
    std::string normal = "Normal";
    for (auto* style : styles->All(W, "style")) {
      defined.insert(StyleKey(Val(style, "styleId")));
      defined.insert(StyleKey(Val(style->First(W, "name"))));
      if (Val(style, "type") == "paragraph" && !Val(style, "default").empty() && On(Val(style, "default")))
        normal = Val(style, "styleId");
    }
    std::map<std::u16string, Node*> exceptions;
    if (latent) {
      for (auto* entry : latent->All(W, "lsdException"))
        exceptions[StyleKey(Val(entry, "name"))] = entry;
    }
    const int count = Units(Val(latent, "count"), 1, INT_MAX, 0, INT_MAX);
    auto supply = [&](std::string id, std::string name, int builtin, int heading) {
      if (defined.contains(StyleKey(id)) || defined.contains(StyleKey(name))) return;
      auto it = exceptions.find(StyleKey(name));
      auto setting = [&](const char* key, const char* fallback) {
        auto value = it == exceptions.end() ? std::string() : Val(it->second, key);
        return value.empty() && builtin < count ? Val(latent, fallback) : value;
      };
      auto* style = styles->Add("style");
      latent_definitions.push_back(style);
      SetWordAttribute(style, "type", "paragraph");
      SetWordAttribute(style, "styleId", id);
      if (id == normal) SetWordAttribute(style, "default", "1");
      SetWordValue(style->Add("name"), name);
      if (id != normal) {
        SetWordValue(style->Add("basedOn"), normal);
        SetWordValue(style->Add("next"), normal);
      }
      auto priority = setting("uiPriority", "defUIPriority");
      SetWordValue(style->Add("uiPriority"), priority.empty() ? "99" : priority);
      for (const auto& [key, attr] : {std::pair{"semiHidden", "defSemiHidden"},
           {"unhideWhenUsed", "defUnhideWhenUsed"}, {"qFormat", "defQFormat"}, {"locked", "defLockedState"}}) {
        auto value = setting(key, attr);
        if (!value.empty() && On(value)) style->Add(key);
      }
      if (heading) {
        auto* para = style->Add("pPr");
        para->Add("keepNext");
        para->Add("keepLines");
        SetWordValue(para->Add("outlineLvl"), base::NumberToString(heading - 1));
      }
      if (heading || id == "Title" || id == "Subtitle") {
        auto* run = style->Add("rPr");
        auto* fonts = run->Add("rFonts");
        SetWordAttribute(fonts, "asciiTheme", "majorHAnsi");
        SetWordAttribute(fonts, "hAnsiTheme", "majorHAnsi");
        SetWordAttribute(fonts, "eastAsiaTheme", "majorEastAsia");
        SetWordAttribute(fonts, "cstheme", "majorBidi");
        if (id == "Subtitle") run->Add("i");
        static constexpr std::array heading_sizes{40, 32, 28, 24, 24, 22, 22, 22, 22};
        const auto half_points = base::NumberToString(heading ? heading_sizes[heading - 1] : id == "Title" ? 56 : 28);
        SetWordValue(run->Add("sz"), half_points);
        SetWordValue(run->Add("szCs"), half_points);
      }
    };
    if (normal == "Normal") supply("Normal", "Normal", 0, 0);
    for (int n = 1; n <= 9; ++n) {
      auto number = base::NumberToString(n);
      supply("Heading" + number, "heading " + number, n, n);
    }
    supply("Title", "Title", 62, 0);
    supply("Subtitle", "Subtitle", 74, 0);
  }
  auto* numbering_part = related_part("numbering");
  Styles formatting(styles, std::move(word_theme), numbering_part, related_part("fontTable"));
  if (numbering_part) {
    Relationships images;
    if (package->ReadLinks(Related(links, "numbering")->target, images)) {
      for (auto* bullet : numbering_part->All(W, "numPicBullet")) {
        const auto id = Val(bullet, "numPicBulletId");
        if (id.empty()) continue;
        Node* content = bullet;
        for (const auto& child : bullet->children)
          if (IsAlternate(*child)) {
            if (auto* branch = SelectBranch(*child)) content = branch;
            break;
          }
        auto* pict = content->First(W, "pict");
        constexpr std::string_view vml = "urn:schemas-microsoft-com:vml";
        auto* shape = DrawingChild(pict, "shape", vml);
        auto* data = DrawingChild(shape, "imagedata", vml);
        auto link = images.find(Attr(data, "id", Ns::kOfficeRel));
        gfx::Size size;
        if (link != images.end() && link->second.Is("image")) {
          const auto css = ShapeStyle(shape);
          auto extent = [&](const char* key) {
            auto it = css.find(key);
            return it == css.end() ? 12 : std::clamp(base::ClampRound(ShapeUnit(it->second, 12)), 1, 8192);
          };
          size = {extent("width"), extent("height")};
        } else {
          Node* drawing = content->First(W, "drawing");
          auto* inline_node = DrawingChild(drawing, "inline", "http://schemas.openxmlformats.org/drawingml/2006/wordprocessingDrawing",
              "http://purl.oclc.org/ooxml/drawingml/wordprocessingDrawing");
          auto* graphic = First(inline_node, A, "graphic");
          auto* pic = DrawingChild(First(graphic, A, "graphicData"), "pic", "http://schemas.openxmlformats.org/drawingml/2006/picture",
              "http://purl.oclc.org/ooxml/drawingml/picture");
          auto* blip = First(pic ? DrawingChild(pic, "blipFill", pic->uri) : nullptr, A, "blip");
          link = images.find(Attr(blip, "embed", Ns::kOfficeRel));
          if (link == images.end() || !link->second.Is("image")) continue;
          auto* extent = DrawingChild(inline_node, "extent", inline_node->uri);
          size = {Units(Attr(extent, "cx"), 9525, 12, 1, 8192), Units(Attr(extent, "cy"), 9525, 12, 1, 8192)};
        }
        formatting.picture_bullets.emplace(id, WordPictureBullet{link->second.target, size});
      }
    }
  }
  for (const auto& [id, num] : formatting.numbers) {
    auto found = formatting.abstracts.find(Val(num->First(W, "abstractNumId")));
    if (found == formatting.abstracts.end()) continue;
    const auto name = StyleKey(Val(found->second->First(W, "name")));
    if (name.empty() || !formatting.named_lists.emplace(name, id).second) continue;
    Block marker;
    marker.num_id = id;
    formatting.List(*doc, marker, formatting.base, false);
  }
  if (auto* vars = First(settings, W, "docVars")) {
    for (auto* var : vars->All(W, "docVar")) {
      auto name = StyleKey(Val(var, "name"));
      if (!name.empty()) formatting.variables.emplace(std::move(name),
          std::make_shared<const std::u16string>(base::UTF8ToUTF16(Val(var))));
    }
  }
  std::set<std::string> materialize;
  if (edits.paragraph_style) edits.paragraph_style_edits.insert_or_assign(
      edits.paragraph_style->first, edits.paragraph_style->second);
  for (const auto& [index, id] : edits.paragraph_style_edits) materialize.insert(id);
  for (const auto& [path, assignments] : edits.story_styles)
    for (const auto& [index, id] : assignments) materialize.insert(id);
  for (auto* definition : latent_definitions) {
    if (materialize.contains(Val(definition, "styleId")))
      materialize.insert(Val(definition->First(W, "basedOn")));
  }
  for (auto* definition : latent_definitions) {
    if (materialize.contains(Val(definition, "styleId")))
      modified.insert(Related(links, "styles")->target);
    else virtual_styles.push_back(styles->Take(definition));
  }
  formatting.page_rgb = doc->word_background.value_or(0xffffff);
  if (auto* strict = First(settings, W, "strictFirstAndLastChars")) formatting.strict_japanese = On(Val(strict));
  for (const char* name : {"noLineBreaksBefore", "noLineBreaksAfter"}) {
    if (!settings) break;
    for (auto* rule : settings->All(W, name)) {
      auto lang = base::ToLowerASCII(Val(rule, "lang"));
      auto& pair = formatting.prohibited[lang];
      if (!pair) pair = std::make_shared<std::pair<std::u16string, std::u16string>>();
      auto value = base::UTF8ToUTF16(Val(rule));
      const bool before = std::string_view(name) == "noLineBreaksBefore";
      const size_t limit = before ? 100 : 50;
      if (value.size() > limit) value.resize(limit - (value[limit - 1] >= 0xd800 && value[limit - 1] <= 0xdbff));
      (before ? pair->first : pair->second) = std::move(value);
    }
  }
  if (auto* math_defaults = First(settings, Ns::kMath, "mathPr")) {
    auto font = Attr(First(math_defaults, Ns::kMath, "mathFont"), "val", Ns::kMath);
    auto align = Attr(First(math_defaults, Ns::kMath, "defJc"), "val", Ns::kMath);
    formatting.break_subtraction = Attr(First(math_defaults, Ns::kMath, "brkBinSub"), "val", Ns::kMath);
    if (auto* flag = First(math_defaults, Ns::kMath, "smallFrac"))
      formatting.small_fractions = On(flag->Attr("val", Ns::kMath));
    formatting.break_binary = Attr(First(math_defaults, Ns::kMath, "brkBin"), "val", Ns::kMath);
    if (auto* flag = First(math_defaults, Ns::kMath, "dispDef"))
      formatting.display_math_defaults = On(flag->Attr("val", Ns::kMath));
    auto margin = [&](std::string_view name) {
      auto* node = First(math_defaults, Ns::kMath, name);
      return node ? TwipUnits(node->Attr("val", Ns::kMath), 15, 96, 0, 100000) : 0;
    };
    formatting.math_left_margin = margin("lMargin");
    formatting.math_right_margin = margin("rMargin");
    formatting.math_wrap_indent = TwipUnits(Attr(First(math_defaults, Ns::kMath, "wrapIndent"), "val", Ns::kMath), 15, 96, 0, 2112);
    if (auto* right = First(math_defaults, Ns::kMath, "wrapRight"))
      formatting.math_wrap_right = On(right->Attr("val", Ns::kMath));
    formatting.integral_limits = Attr(First(math_defaults, Ns::kMath, "intLim"), "val", Ns::kMath);
    formatting.nary_limits = Attr(First(math_defaults, Ns::kMath, "naryLim"), "val", Ns::kMath);
    if (!font.empty()) formatting.math_family = std::move(font);
    if (!align.empty()) formatting.math_alignment = std::move(align);
  }
  if (auto* flag = First(First(settings, W, "compat"), W, "splitPgBreakAndParaMark"))
    formatting.split_page_break_mark = On(Val(flag));
  if (auto* flag = First(First(settings, W, "compat"), W, "doNotUseHTMLParagraphAutoSpacing"))
    formatting.fixed_auto_spacing = On(Val(flag));
  if (!saving) {
    if (auto* table = Related(links, "fontTable")) formatting.embedded_fonts = WordFonts::Read(*package, table->target);
  }
  if (compatibility < 15)
    formatting.hyphen_zone = TwipUnits(Val(First(settings, W, "hyphenationZone")), 1, 360, 0, 31680) / 15.f;
  unsigned limit;
  if (base::StringToUint(Val(First(settings, W, "consecutiveHyphenLimit")), &limit) && limit <= 65535)
    formatting.consecutive_hyphen_limit = limit;
  if (auto* flag = First(settings, W, "autoHyphenation")) formatting.auto_hyphenation = On(Val(flag));
  if (auto* flag = First(settings, W, "doNotHyphenateCaps")) formatting.hyphenate_caps = !On(Val(flag));
  if (formatting.base.language.empty()) formatting.base.language = language("val");
  if (auto* flag = First(First(settings, W, "compat"), W, "balanceSingleByteDoubleByteWidth"))
    formatting.balance_space_width = On(Val(flag));
  const auto compression = Val(First(settings, W, "characterSpacingControl"));
  if (compression == "compressPunctuation") formatting.compression = ParagraphFormat::Compression::kPunctuation;
  if (compression == "compressPunctuationAndJapaneseKana") formatting.compression = ParagraphFormat::Compression::kPunctuationAndKana;
  if (formatting.base.east_asian_language.empty()) formatting.base.east_asian_language = language("eastAsia");
  if (formatting.base.bidi_language.empty()) formatting.base.bidi_language = language("bidi");
  if (auto* flag = First(First(settings, W, "compat"), W, "doNotLeaveBackslashAlone"))
    formatting.yen_for_backslash = On(Val(flag));
  if (auto* flag = First(First(settings, W, "compat"), W, "spaceForUL"))
    formatting.space_for_underline = On(Val(flag));
  if (auto* flag = First(First(settings, W, "compat"), W, "ulTrailSpace"))
    formatting.trim_underlined_spaces = !On(Val(flag));
  if (auto* flag = First(First(settings, W, "compat"), W, "doNotExpandShiftReturn"))
    formatting.justify_soft_breaks = !On(Val(flag));
  auto compat_enabled = [&](std::string_view name) {
    auto* flag = First(First(settings, W, "compat"), W, name);
    return flag && On(Val(flag));
  };
  formatting.ignore_numbering_indent = compat_enabled("doNotUseIndentAsNumberingTabStop");
  const bool preserve_punctuation = compat_enabled("doNotUseEastAsianBreakRules");
  const bool contain_punctuation = compat_enabled("doNotWrapTextWithPunct");
  formatting.default_tab = TwipUnits(Val(First(settings, W, "defaultTabStop")), 15, 48, 1, 8192);
  const auto decimal = base::UTF8ToUTF16(Val(First(settings, W, "decimalSymbol")));
  if (decimal.size() == 1) formatting.decimal_symbol = decimal.front();
  doc->even_headers = First(settings, W, "evenAndOddHeaders") && On(Val(First(settings, W, "evenAndOddHeaders")));
  doc->original_even_headers = doc->even_headers;
  if (edits.enable_even_headers && !doc->even_headers) {
    if (!editable || !(settings = EnsureWordSettings(*this, root, settings))) return false;
    Node* flag = settings->First(W, "evenAndOddHeaders");
    if (!flag) {
      // CT_Settings places evenAndOddHeaders immediately before bookFoldRevPrinting.
      constexpr std::string_view following = " bookFoldRevPrinting bookFoldPrinting bookFoldPrintingSheets drawingGridHorizontalSpacing drawingGridVerticalSpacing displayHorizontalDrawingGridEvery displayVerticalDrawingGridEvery doNotUseMarginsForDrawingGridOrigin drawingGridHorizontalOrigin drawingGridVerticalOrigin doNotShadeFormData noPunctuationKerning characterSpacingControl printTwoOnOne strictFirstAndLastChars noLineBreaksAfter noLineBreaksBefore savePreviewPicture doNotValidateAgainstSchema saveInvalidXml ignoreMixedContent alwaysShowPlaceholderText doNotDemarcateInvalidXml saveXmlDataOnly useXSLTWhenSaving saveThroughXslt showXMLTags alwaysMergeEmptyNamespace updateFields hdrShapeDefaults footnotePr endnotePr compat docVars rsids mathPr attachedSchema themeFontLang clrSchemeMapping doNotIncludeSubdocsInStats doNotAutoCompressPictures forceUpgrade captions readModeInkLockDown smartTagType schemaLibrary shapeDefaults doNotEmbedSmartTags decimalSymbol listSeparator ";
      flag = Property(settings, "evenAndOddHeaders", following);
    }
    SetWordValue(flag, "1");
    modified.insert(Related(links, "settings")->target);
    doc->even_headers = true;
  }
  std::vector<Node*> properties;
  CollectSections(body, properties, section_ends);
  properties.push_back(body->First(W, "sectPr"));
  std::set<Node*> changed_sections;
  if ((!edits.new_stories.empty() && !editable) || !PrepareStoryParts(*this, body, properties, edits, changed_sections)) return false;
  if (!edits.pages.empty() && edits.pages.rbegin()->first >= properties.size()) return false;
  doc->sections.resize(properties.size());
  for (auto* section : properties) {
    auto& layout = doc->word_sections.emplace_back();
    const PageGeometry original = ReadPageGeometry(section);
    auto enabled = [](Node* n) { return n && On(Val(n)); };
    auto* form_prot = First(section, W, "formProt");
    layout.protected_for_forms = !form_prot || enabled(form_prot);
    layout.top_align_cells_with_floats = enabled(First(First(settings, W, "compat"), W, "doNotVertAlignCellWithSp"));
    layout.grid_in_tables = enabled(First(First(settings, W, "compat"), W, "adjustLineHeightInTable"));
    layout.clip_rows_constrained_by_floating_tables = enabled(First(First(settings, W, "compat"), W, "doNotBreakConstrainedForcedTable"));
    layout.keep_table_width_beside_frames = enabled(First(First(settings, W, "compat"), W, "doNotAutofitConstrainedTables"));
    if (auto* grid = First(section, W, "docGrid")) {
      auto type = Val(grid, "type");
      if (type == "lines" || type == "linesAndChars" || type == "snapToChars") {
        layout.grid.line_pitch = TwipUnits(Val(grid, "linePitch"), 1, 0, 0, 48000) / 15.f;
        if (type != "lines") {
          layout.grid.preserve_punctuation = preserve_punctuation;
          layout.grid.contain_punctuation = contain_punctuation;
          layout.grid.characters = type == "snapToChars" ? WordGrid::Characters::kSnap : WordGrid::Characters::kSpacing;
          int delta = 0;
          base::StringToInt(Val(grid, "charSpace"), &delta);
          layout.grid.spacing = std::clamp(delta / 3072.f, -2048.f, 2048.f);
          auto half_points = formatting.Paragraph("").second.half_points;
          layout.grid.character_pitch = std::max(1.f, (half_points ? half_points : 22) * 2.f / 3 + layout.grid.spacing);
        }
      }
    }
    auto* lines = First(section, W, "lnNumType");
    const int interval = Units(Val(lines, "countBy"), 1, 0, 0, 100);
    if (interval) {
      auto& numbering = layout.line_numbering.emplace();
      const auto restart = Val(lines, "restart");
      if (restart == "continuous") numbering.restart = WordSection::LineNumbering::kContinuous;
      if (restart == "newSection") numbering.restart = WordSection::LineNumbering::kSection;
      numbering.skip = Units(Val(lines, "start"), 1, 0, 0, 32767);
      numbering.interval = interval;
      numbering.distance = TwipUnits(Val(lines, "distance"), 15, 8, 0, 32768);
    }
    layout.mirror = enabled(First(settings, W, "mirrorMargins"));
    layout.gutter_top = enabled(First(settings, W, "gutterAtTop")) && !layout.mirror;
    layout.rtl_columns = enabled(First(section, W, "bidi"));
    layout.gutter_right = enabled(First(section, W, "rtlGutter"));
    layout.gutter_twips = TwipUnits(Val(First(section, W, "pgMar"), "gutter"), 1, 0, 0, 1000000);
    layout.original_geometry = original;
    layout.SetGeometry(original);
    // Match the body editor's handling of locked content and pending revisions.
    layout.setup_editable = editable && !package->signed_package && (!First(section, W, "sectPrChange") || changed_sections.contains(section));
    for (Node* parent = section ? section->parent.get() : nullptr; parent && parent != body; parent = parent->parent) {
      if (parent->Is(W, "sdt") || parent->Is(W, "ins") || parent->Is(W, "moveTo") ||
          IsAlternate(*parent) || (parent->Is(W, "pPr") && parent->First(W, "pPrChange")))
        layout.setup_editable = false;
    }
    auto requested = edits.pages.find(doc->word_sections.size() - 1);
    if (requested != edits.pages.end()) {
      if (!layout.setup_editable) return false;
      if (!section) section = body->Add("sectPr");
      WritePageGeometry(*this, section, original, requested->second);
      layout.SetGeometry(requested->second);
      modified.insert(package->main);
    }
    if (auto* borders = First(section, W, "pgBorders")) {
      auto& result = layout.page_borders.emplace();
      result.surround_header = !enabled(First(settings, W, "bordersDoNotSurroundHeader"));
      result.surround_footer = !enabled(First(settings, W, "bordersDoNotSurroundFooter"));
      result.from_page = Val(borders, "offsetFrom") == "page";
      result.behind_text = Val(borders, "zOrder") == "back";
      result.first_page = Val(borders, "display") != "notFirstPage";
      result.other_pages = Val(borders, "display") != "firstPage";
      constexpr std::array sides{"left", "right", "top", "bottom"};
      for (size_t i = 0; i < sides.size(); ++i) {
        auto* edge = First(borders, W, sides[i]);
        result.edges[i] = ReadWordBorder(edge, formatting.theme);
        result.space[i] = base::ClampRound(Units(Val(edge, "space"), 1, 0, 0, 31) * 4. / 3.);
      }
    }
    const auto direction = Val(First(section, W, "textDirection"));
    layout.vertical_text = direction == "tbRl" || direction == "rl";
    layout.rotated_east_asian = direction == "lrTbV" || direction == "tbV";
    layout.vertical_alignment = Val(First(section, W, "vAlign"));
    layout.type = Val(First(section, W, "type"));
    layout.title_page = First(section, W, "titlePg") && On(Val(First(section, W, "titlePg")));
    auto* numbers = First(section, W, "pgNumType");
    layout.start = Units(Val(numbers, "start"), 1, -1, 0, INT_MAX);
    if (!Val(numbers, "fmt").empty()) layout.numbering = Val(numbers, "fmt");
    int level;
    if (base::StringToInt(Val(numbers, "chapStyle"), &level) && level >= 1 && level <= 9)
      layout.chapter_level = level;
    const auto separator = Val(numbers, "chapSep");
    if (separator == "colon") layout.chapter_separator = u':';
    else if (separator == "period") layout.chapter_separator = u'.';
    else if (separator == "emDash") layout.chapter_separator = u'\u2014';
    else if (separator == "enDash") layout.chapter_separator = u'\u2013';
    auto* columns = First(section, W, "cols");
    if (columns) {
      layout.column_separator = !Val(columns, "sep").empty() && On(Val(columns, "sep"));
      layout.column_gap = TwipUnits(Val(columns, "space"), 15, 48, 0, 32000);
      layout.equal_columns = Units(Val(columns, "num"), 1, 1, 1, 64);
      if (!On(Val(columns, "equalWidth"))) {
        for (auto* col : columns->All(W, "col")) {
          if (layout.columns.size() == 64) break;
          layout.columns.push_back({TwipUnits(Val(col, "w"), 15, 1, 1, 32000),
                                    TwipUnits(Val(col, "space"), 15, 0, 0, 32000)});
        }
      }
    }
    if ((columns && (Units(Val(columns, "num"), 1, 1, 1, 64) > 1 || columns->All(W, "col").size() > 1)) ||
        layout.type == "continuous" || layout.type == "nextColumn" ||
        (layout.numbering != "decimal" && layout.numbering != "lowerRoman" && layout.numbering != "upperRoman" &&
         layout.numbering != "lowerLetter" && layout.numbering != "upperLetter"))
      doc->reliable_page_fields = false;
    if (doc->word_sections.size() > 1) {
      const auto& previous = doc->word_sections[doc->word_sections.size() - 2];
      layout.headers = previous.headers;
      layout.footers = previous.footers;
    }
    for (std::string kind : {"header", "footer"}) {
      if (!section) break;
      for (auto* ref : section->All(W, kind + "Reference")) {
        auto rel = links.find(Attr(ref, "id", Ns::kOfficeRel));
        if (rel == links.end() || !rel->second.Is(kind)) continue;
        const auto& path = rel->second.target;
        const auto type = Val(ref, "type");
        if (type != "first" && type != "even" && type != "default") continue;
        layout.direct_story_refs.emplace(kind == "header", type);
        (kind == "header" ? layout.headers : layout.footers)[type] = path;
        if (doc->word_stories.contains(path)) continue;
        auto* part = package->Part(path);
        if (!part || !part->Is(W, kind == "header" ? "hdr" : "ftr")) continue;
        OfficeDocument story;
        story.imported_pictures = doc->imported_pictures;
        story.sections.emplace_back();
        story.word_sections.push_back(layout);
        Model sub(*package, story);
        if (!package->ReadLinks(path, sub.links)) return false;
        std::vector<WordField> nested;
        int story_row = 0;
        sub.page_story = true;
        if (!Body(sub, part, formatting, story_row, -1, -1, editable, nested)) return false;
        if (!doc->last_word_save.is_null() && editable && !doc->track_revisions) {
          for (auto& [position, value] : OfficeDocument::SavedPropertyValues(story.blocks, doc->last_word_save, doc->path, doc->word_revision))
            edits.section_page_results[path][position] = std::move(value);
        }
        if (auto update = edits.section_page_results.find(path); update != edits.section_page_results.end()) {
          for (const auto& [position, value] : update->second) {
            const auto [block, run] = position;
            if (block >= sub.bindings.size() || run >= sub.bindings[block].leaves.size()) continue;
            auto* leaf = sub.bindings[block].leaves[run];
            auto field = sub.story_section_fields.find(leaf);
            if (field == sub.story_section_fields.end()) continue;
            if (!value) SetWordAttribute(field->second, "dirty", "true");
            else if (leaf->Value() != base::UTF16ToUTF8(*value)) {
              if (!sub.WriteWordField(leaf, story.blocks[block].runs[run], *value)) return false;
            }
            else continue;
            modified.insert(path);
          }
        }
        auto edits_for_part = edits.stories.find(path);
        if (edits_for_part != edits.stories.end()) {
          for (const auto& [i, edit] : edits_for_part->second) {
            if (i >= story.blocks.size() || !story.blocks[i].editable ||
                !WriteStoryEdit(*this, sub.bindings[i], story.blocks[i], edit)) return false;
          }
          modified.insert(path);
        }
        if (auto it = edits.story_styles.find(path); it != edits.story_styles.end()) {
          for (const auto& [index, id] : it->second) {
            const auto style = formatting.by_id.find(id);
            if (index >= story.blocks.size() || !story.blocks[index].editable || style == formatting.by_id.end() ||
                Val(style->second, "type") != "paragraph") return false;
            auto& binding = sub.bindings[index];
            if (!binding.container || !binding.container->Is(W, "p") || !binding.joined_paragraphs.empty()) return false;
            ReapplyWordStyle(*this, formatting, story.blocks[index], binding.container, id);
          }
          modified.insert(path);
        }
        story.NumberParagraphs();
        doc->has_file_name_field |= story.has_file_name_field;
        doc->word_stories.emplace(path, std::move(story.blocks));
      }
    }
  }
  for (const auto& [path, changes] : edits.stories)
    if (!modified.contains(path)) return false;
  for (const auto& [path, assignments] : edits.story_styles)
    if (!doc->word_stories.contains(path)) return false;
  doc->paper_width = std::ranges::max_element(doc->word_sections, {}, &WordSection::paper_width)->paper_width;
  std::vector<WordField> fields;
  doc->default_word_paragraph = formatting.Paragraph("").first;
  // Emit endnote paragraphs into the read-only document flow before advancing
  // the section. Source indices, bookmarks and table anchors then keep the
  // same order on opening and when binding a save against the original XML.
  const auto* endnote_link = Related(links, "endnotes");
  std::map<int, Node*> endnotes;
  std::array<Node*, 3> endnote_dividers{};
  Relationships endnote_links;
  if (endnote_link) {
    auto* part = package->Part(endnote_link->target);
    if (!part || !part->Is(W, "endnotes") ||
        !ContentType(*package, endnote_link->target, "wordprocessingml.endnotes") ||
        !package->ReadLinks(endnote_link->target, endnote_links)) return false;
    for (Node* note : part->All(W, "endnote")) {
      const auto type = Val(note, "type");
      int id;
      if (!base::StringToInt(Val(note, "id"), &id)) continue;
      if (type.empty() || type == "normal") endnotes.try_emplace(id, note);
      else if (type == "separator" || type == "continuationSeparator" || type == "continuationNotice") {
        auto* config = First(settings, W, "endnotePr");
        const auto refs = config ? config->All(W, "endnote") : std::vector<Node*>{};
        if (refs.empty() || std::ranges::any_of(refs, [&](Node* ref) { return Val(ref, "id") == Val(note, "id"); }))
          endnote_dividers[type == "continuationNotice" ? 2 : int(type == "continuationSeparator")] = note;
      }
    }
  }
  std::vector<int> pending_endnotes, document_endnotes;
  std::map<int, std::u16string> endnote_labels;
  size_t section_start = 0;
  int64_t endnote_number = 1;
  auto emit_endnotes = [&]() {
    if (endnotes.empty()) return true;
    auto* section = properties[word_section];
    auto* local = First(section, W, "endnotePr");
    auto* global = First(settings, W, "endnotePr");
    auto setting = [&](std::string_view name) {
      auto* item = First(local, W, name);
      return Val(item ? item : First(global, W, name));
    };
    if (word_section == 0 || setting("numRestart") == "eachSect")
      endnote_number = Units(setting("numStart"), 1, 1, 0, INT_MAX);
    auto format = setting("numFmt");
    if (format.empty()) format = "lowerRoman";
    const bool section_end = setting("pos") == "sectEnd";
    for (size_t i = section_start; i < doc->blocks.size(); ++i) {
      auto& paragraph = doc->blocks[i];
      for (size_t r = 0; r < paragraph.runs.size(); ++r) {
        auto& run = paragraph.runs[r];
        if (!endnotes.contains(run.endnote_id) || !run.endnote_mark) continue;
        auto [label, added] = endnote_labels.try_emplace(run.endnote_id);
        if (added) {
          if (!run.text.empty()) label->second = WordNumber(endnote_number++, format);
          (section_end ? pending_endnotes : document_endnotes).push_back(run.endnote_id);
        }
        paragraph.original[r].text = run.text = label->second;
      }
    }
    const bool last_section = word_section + 1 == properties.size();
    auto* suppress = First(section, W, "noEndnote");
    if (last_section)
      pending_endnotes.insert(pending_endnotes.end(), document_endnotes.begin(), document_endnotes.end());
    if (last_section || !(suppress && On(Val(suppress)))) {
      links.swap(endnote_links);
      for (int id : pending_endnotes) {
        size_t first = doc->blocks.size();
        std::vector<WordField> nested;
        if (!Body(*this, endnotes.at(id), formatting, row, -1, -1, false, nested)) return false;
        for (size_t i = first; i < doc->blocks.size(); ++i) {
          auto& paragraph = doc->blocks[i];
          paragraph.starts_footnote = i == first;
          paragraph.endnote_paragraph = true;
          paragraph.endnote_owner = id;
          bindings[i].part = endnote_link->target;
          if (editable && !doc->track_revisions && bindings[i].container && bindings[i].container->parent == endnotes.at(id)) {
            paragraph.note_address.emplace(static_cast<size_t>(id), i-first);
            RegisterNote({NoteKind::kEndnote, static_cast<size_t>(id), i-first}, endnote_link->target, bindings[i].container);
          }
          for (size_t r = 0; r < paragraph.runs.size(); ++r)
            if (paragraph.runs[r].endnote_mark)
              paragraph.original[r].text = paragraph.runs[r].text = endnote_labels.at(id);
        }
      }
      links.swap(endnote_links);
      pending_endnotes.clear();
    }
    section_start = doc->blocks.size();
    return true;
  };
  base::FunctionRef<bool()> finish_section(emit_endnotes);
  // A body ending in a table can omit the paragraph where typing resumes.
  // Bind it through the normal paragraph reader on both open and save so that
  // edits to this position use the same source index and paragraph writer.
  if (editable && !package->signed_package && !doc->original_preview.has_value()) {
    for (auto it = body->children.rbegin(); it != body->children.rend(); ++it) {
      const auto& node = **it;
      if (node.name.empty() || node.name.starts_with('#') || node.name.starts_with('?') ||
          node.Is(W, "sectPr") || node.Is(W, "bookmarkEnd") || node.Is(W, "commentRangeEnd") ||
          node.Is(W, "permEnd")) continue;
      if (node.Is(W, "tbl")) body->Add("p", body->First(W, "sectPr"));
      break;
    }
  }
  if (!editable && Val(protection, "edit") == "readOnly" && !package->signed_package && !doc->opening_viewport)
    ReadEveryoneRanges(*this, body);
  permission_text_only = !Val(protection, "formatting").empty() && On(Val(protection, "formatting"));
  if (!Body(*this, body, formatting, row, -1, -1, editable || doc->filling_forms || !permission_text.empty(), fields, std::nullopt, nullptr, nullptr, &finish_section) ||
      !emit_endnotes()) return false;
  // A reference without either range boundary anchors the thread at a point.
  for (const auto& [id, point] : comment_references)
    doc->comment_ranges.try_emplace(id, OfficeDocument::CommentRange{point, point});
  auto append_default_divider = [](OfficeDocument& story, bool continuation) {
    auto& paragraph = story.blocks.emplace_back();
    paragraph.starts_footnote = true;
    paragraph.runs.emplace_back();
    auto& rule = paragraph.pictures.emplace_back();
    rule.note_rule = continuation ? InlinePicture::NoteRule::kContinuation : InlinePicture::NoteRule::kSeparator;
    rule.size.set_height(6);
  };
  if (has_footnotes) {
    auto* global = First(settings, W, "footnotePr");
    std::map<int, std::u16string> labels;
    std::map<int, size_t> note_sections;
    size_t last_section = SIZE_MAX;
    int64_t number = 1;
    for (auto& block : doc->blocks) {
      auto* local = First(properties[block.section], W, "footnotePr");
      auto setting = [&](std::string_view tag) {
        auto* value = First(local, W, tag);
        return Val(value ? value : First(global, W, tag));
      };
      if (last_section != block.section) {
        auto& section = doc->word_sections[block.section];
        section.note_start = Units(setting("numStart"), 1, 1, 0, INT_MAX);
        section.note_restart = setting("numRestart");
        section.note_format = setting("numFmt");
        section.notes_beneath_text = setting("pos") == "beneathText";
      }
      if (last_section == SIZE_MAX || (last_section != block.section && setting("numRestart") == "eachSect"))
        number = Units(setting("numStart"), 1, 1, 0, INT_MAX);
      last_section = block.section;
      for (size_t i = 0; i < block.runs.size(); ++i) {
        auto& run = block.runs[i];
        if (!run.footnote_mark || run.footnote_id < 0) continue;
        auto [it, added] = labels.try_emplace(run.footnote_id);
        if (added) {
          note_sections.emplace(run.footnote_id, block.section);
          if (!run.text.empty()) it->second = WordNumber(number++, setting("numFmt"));
        }
        block.original[i].text = run.text = it->second;
      }
    }
    if (auto* link = Related(links, "footnotes"); link && !labels.empty()) {
      auto* part = package->Part(link->target);
      if (!part || !part->Is(W, "footnotes") ||
          !ContentType(*package, link->target, "wordprocessingml.footnotes")) return false;
      OfficeDocument story;
      story.imported_pictures = doc->imported_pictures;
      story.sections.emplace_back();
      story.word_sections.push_back(doc->word_sections.front());
      Model sub(*package, story);
      if (!package->ReadLinks(link->target, sub.links)) return false;
      int note_row = 0;
      std::set<int> special_notes;
      if (global) {
        for (auto* reference : global->All(W, "footnote")) {
          int id;
          if (base::StringToInt(Val(reference, "id"), &id)) special_notes.insert(id);
        }
      }
      std::array<bool, 2> has_separator{};
      bool has_notice = false;
      for (auto* note : part->All(W, "footnote")) {
        int id;
        const auto type = Val(note, "type");
        if (!base::StringToInt(Val(note, "id"), &id)) continue;
        const bool continuation = type == "continuationSeparator";
        const bool separator = continuation || type == "separator";
        const bool notice = type == "continuationNotice";
        if (notice) {
          if (!special_notes.contains(id) || has_notice) continue;
          has_notice = true;
        } else if (separator) {
          if (!special_notes.contains(id) || has_separator[continuation]) continue;
          has_separator[continuation] = true;
        } else if ((!type.empty() && type != "normal") || !labels.contains(id) || doc->footnote_ranges.contains(id)) {
          continue;
        }
        story.word_sections.front().grid = doc->word_sections[separator || notice ? 0 : note_sections.at(id)].grid;
        size_t first = story.blocks.size();
        std::vector<WordField> nested;
        if (!Body(sub, note, formatting, note_row, -1, -1, false, nested)) return false;
        if (first < story.blocks.size()) story.blocks[first].starts_footnote = true;
        if (notice) {
          doc->footnote_continuation_notice = {first, story.blocks.size()};
        } else if (separator) {
          doc->footnote_separators[continuation] = {first, story.blocks.size()};
        } else {
          for (size_t i = first; i < story.blocks.size(); ++i)
            for (auto& run : story.blocks[i].runs)
              if (run.footnote_mark) run.text = labels.at(id);
          doc->footnote_ranges[id] = {first, story.blocks.size()};
          if (editable && !doc->track_revisions) for (size_t i = first; i < story.blocks.size(); ++i) {
            auto* paragraph = sub.bindings[i].container.get();
            if (paragraph && paragraph->parent == note) {
              story.blocks[i].note_address.emplace(static_cast<size_t>(id), i-first);
              RegisterNote({NoteKind::kFootnote, static_cast<size_t>(id), i-first}, link->target, paragraph);
            }
          }
        }
      }
      for (bool continuation : {false, true}) {
        if (has_separator[continuation]) continue;
        const size_t first = story.blocks.size();
        append_default_divider(story, continuation);
        doc->footnote_separators[continuation] = {first, first + 1};
      }
      story.RefreshCaptionFields();
      doc->footnote_paragraphs = std::move(story.blocks);
    }
  }
  if (!endnote_labels.empty()) {
    OfficeDocument story;
    story.imported_pictures = doc->imported_pictures;
    story.sections.emplace_back();
    story.word_sections.push_back(doc->word_sections.front());
    Model sub(*package, story);
    sub.links = endnote_links;
    int note_row = 0;
    const size_t offset = doc->footnote_paragraphs.size();
    for (bool continuation : {false, true}) {
      const size_t first = story.blocks.size();
      if (auto* divider = endnote_dividers[continuation]) {
        std::vector<WordField> nested;
        if (!Body(sub, divider, formatting, note_row, -1, -1, false, nested)) return false;
      } else {
        append_default_divider(story, continuation);
      }
      if (first < story.blocks.size()) story.blocks[first].starts_footnote = true;
      doc->endnote_separators[continuation] = {offset + first, offset + story.blocks.size()};
    }
    if (auto* notice = endnote_dividers[2]) {
      const size_t first = story.blocks.size();
      std::vector<WordField> nested;
      if (!Body(sub, notice, formatting, note_row, -1, -1, false, nested)) return false;
      doc->endnote_continuation_notice = {offset + first, offset + story.blocks.size()};
    }
    story.RefreshCaptionFields();
    for (auto& paragraph : story.blocks) doc->footnote_paragraphs.push_back(std::move(paragraph));
  }
  std::set<std::string> used_styles;
  for (const auto& block : doc->blocks) {
    used_styles.insert(block.style);
    for (const auto& run : block.runs)
      if (!run.character_style.empty()) used_styles.insert(run.character_style);
  }
  std::map<std::string, std::pair<int, std::string>> style_order;
  const auto sort = Val(First(settings, W, "stylePaneSortMethod"));
  auto flag = [](Node* style, std::string_view name) {
    auto* setting = style->First(W, name);
    return setting && On(Val(setting));
  };
  for (const auto& [id, definition] : formatting.by_id) {
    if (id.empty()) continue;
    const auto type = Val(definition, "type");
    if (type != "paragraph" && type != "character") continue;
    auto name = Val(definition->First(W, "name"));
    if (type == "character") {
      doc->character_style_names.emplace(id, name.empty() ? id : std::move(name));
      continue;
    }
    doc->paragraph_style_levels.emplace(id, formatting.Paragraph(id).first.outline);
    if (flag(definition, "autoRedefine")) doc->auto_redefine_styles.insert(id);
    doc->paragraph_style_names.emplace(id, name.empty() ? id : std::move(name));
    if (auto base_id = Val(definition->First(W, "basedOn")); !base_id.empty())
      doc->paragraph_style_bases.emplace(id, std::move(base_id));
    const auto linked = Val(definition->First(W, "link"));
    const auto target = formatting.by_id.find(linked);
    if (target != formatting.by_id.end() && Val(target->second, "type") == "character")
      doc->linked_character_styles.emplace(id, linked);
    if (flag(definition, "hidden")) continue;
    if (flag(definition, "semiHidden") && !(flag(definition, "unhideWhenUsed") &&
        (used_styles.contains(id) || (!linked.empty() && used_styles.contains(linked))))) continue;
    auto& [priority, key] = style_order[id];
    if (sort == "basedOn" || sort == "0003") key = Val(definition->First(W, "basedOn"));
    else if (sort == "font" || sort == "0002") key = formatting.Paragraph(id).first.mark.family;
    else if (sort == "type" || sort == "0004") priority = doc->linked_character_styles.contains(id) ? 0 : 1;
    else if (sort != "name" && sort != "0000")
      priority = Units(Val(definition->First(W, "uiPriority")), 1, INT_MAX, 0, INT_MAX);
    (flag(definition, "qFormat") ? doc->quick_styles : doc->other_styles).push_back(id);
  }
  auto style_less = [&](const auto& a, const auto& b) {
    return std::tie(style_order.at(a), doc->paragraph_style_names.at(a), a) <
           std::tie(style_order.at(b), doc->paragraph_style_names.at(b), b);
  };
  std::ranges::sort(doc->quick_styles, style_less);
  std::ranges::sort(doc->other_styles, style_less);
  if ((!edits.added_comments.empty() && !comments_writable) ||
      ((!edits.added_comments.empty() || !edits.added_bookmarks.empty()) && !AddWordRangeMarkers(*this, root, edits, extended_comments_path))) return false;
  for (const auto& [index, id] : edits.paragraph_style_edits) {
    if (index >= bindings.size() || !doc->blocks[index].editable || doc->blocks[index].permission_range ||
        !doc->paragraph_style_names.contains(id)) return false;
    auto& binding = bindings[index];
    if (!binding.container || !binding.container->Is(W, "p") || !binding.joined_paragraphs.empty()) return false;
    const auto& selection = edits.style_selection;
    const auto& block = doc->blocks[index];
    if (!selection.is_empty() && doc->linked_character_styles.contains(id)) {
      BlockEdit change;
      change.paragraphs.push_back({"", {}, block.bidi});
      size_t offset = 0;
      for (const auto& run : block.original) {
        const size_t end = offset + run.text.size();
        const size_t first = std::clamp<size_t>(selection.GetMin(), offset, end);
        const size_t last = std::clamp<size_t>(selection.GetMax(), offset, end);
        auto piece = [&](size_t from, size_t to, bool selected) {
          auto& span = change.runs.emplace_back(run);
          span.text = run.text.substr(from - offset, to - from);
          if (selected) span.character_style = doc->linked_character_styles.at(id);
        };
        if (first == last) change.runs.push_back(run);
        else {
          if (offset < first) piece(offset, first, false);
          piece(first, last, true);
          if (last < end) piece(last, end, false);
        }
        offset = end;
      }
      if (selection.GetMax() > offset || !UpdateWord(binding, block, change)) return false;
    } else ReapplyWordStyle(*this, formatting, block, binding.container, id);
    auto reveal = [&](const std::string& style_id) {
      auto* definition = formatting.by_id.at(style_id);
      if (!flag(definition, "semiHidden") || !flag(definition, "unhideWhenUsed")) return;
      definition->Take(definition->First(W, "semiHidden"));
      modified.insert(Related(links, "styles")->target);
    };
    reveal(id);
    if (!selection.is_empty() && doc->linked_character_styles.contains(id)) reveal(doc->linked_character_styles.at(id));
    modified.insert(binding.part);
  }
  InsertedTableRows inserted;
  std::map<size_t, Node*> resize_tables;
  for (const auto& edit : edits.word_table_resizes) {
    if (!editable || edit.anchor >= bindings.size()) return false;
    auto* owner = bindings[edit.anchor].container.get();
    while (owner && !owner->Is(W, "tbl")) owner = owner->parent;
    resize_tables[edit.anchor] = owner;
  }
  for (const auto& edit : edits.word_table_resizes) {
    if (!ResizeWordTable(*this, body, resize_tables.at(edit.anchor), formatting, edit, inserted)) return false;
  }
  for (const auto& [table, additions] : inserted) {
    int position = 0;
    for (auto* inserted_candidate : table->All(W, "tr")) {
      ++position;
      if (additions.second.contains(inserted_candidate)) doc->inserted_word_rows.emplace(additions.first, position);
    }
  }
  auto remember_style = [&](std::string id) {
    while (!doc->paragraph_styles.contains(id)) {
      auto [next, base] = formatting.Paragraph(id);
      formatting.List(*doc, next, base);
      doc->paragraph_styles.emplace(id, static_cast<const ParagraphFormat&>(next));
      id = next.next_style;
    }
  };
  remember_style(doc->default_word_paragraph.style);
  for (const Block& block : doc->blocks) remember_style(block.style);
  for (const auto& entry : doc->paragraph_style_names) remember_style(entry.first);
  if (saving && !stale_repeat_fields.empty()) {
    std::map<size_t, WordCheckboxValue> cached;
    for (size_t id : stale_repeat_fields)
      if (!edits.checkboxes.contains(id)) cached.emplace(id, doc->checkboxes[id].current);
    if (!WriteCheckboxes(*this, cached, true)) return false;
  }
  if (edits.word_drawing_move) {
    const auto& [id, delta] = *edits.word_drawing_move;
    auto found = movable_word_drawings.find(id);
    if (!editable || found == movable_word_drawings.end() || !found->second) return false;
    auto* anchor = found->second;
    for (const auto& [tag, distance] : {std::pair{"positionH", delta.x()}, std::pair{"positionV", delta.y()}}) {
      auto* pos = DrawingChild(anchor, tag, anchor->uri);
      auto* offset = DrawingChild(pos, "posOffset", anchor->uri);
      int emu;
      if (!offset || !base::StringToInt(offset->Value(), &emu)) return false;
      const int64_t moved = emu + int64_t(distance) * 9525;
      if (!base::IsValueInRangeForNumericType<int>(moved)) return false;
      offset->SetText(base::NumberToString(moved));
    }
    modified.insert(package->main);
  }
  if (!WriteCheckboxes(*this, edits.checkboxes)) return false;
  if (edits.forms_protection && !WriteFormsProtection(*this, root, settings, protection, *edits.forms_protection)) return false;
  doc->NumberParagraphs();
  doc->can_move_chapters = editable && !package->signed_package && !doc->track_revisions && !doc->opening_viewport;
  if (edits.move_chapter) {
    const auto [from, to] = *edits.move_chapter;
    if (!doc->CanMoveChapter(from, to)) return false;
    auto chapter_end = [&](size_t index) -> size_t {
      for (size_t i = index + 1; i < doc->blocks.size(); ++i) {
        if (doc->blocks[i].body_paragraph && doc->blocks[i].outline <= doc->blocks[index].outline)
          return i;
      }
      return SIZE_MAX;
    };
    edits.chapter_moves.push_back({std::min(from, to), from < to ? chapter_end(from) : from, chapter_end(std::max(from, to))});
  }
  for (const auto& cut : edits.chapter_moves) {
    if (!doc->can_move_chapters || cut.first >= bindings.size() || cut.middle >= bindings.size() ||
        (cut.end != SIZE_MAX && cut.end >= bindings.size())) return false;
    auto* start_node = bindings[cut.first].container.get();
    auto* middle_node = bindings[cut.middle].container.get();
    auto* end_node = cut.end == SIZE_MAX ? body->First(W, "sectPr") : bindings[cut.end].container.get();
    if (!start_node || start_node->parent != body || !middle_node || middle_node->parent != body ||
        (cut.end != SIZE_MAX && (!end_node || end_node->parent != body))) return false;
    auto locate = [&](Node* node) {
      auto pos = std::ranges::find(body->children, node, &std::unique_ptr<Node>::get);
      if (!node || !node->Is(W, "p")) return pos;
      // Body-level range starts immediately preceding a heading belong to it.
      for (auto it = pos; it != body->children.begin();) {
        const auto& preceding = *--it;
        if (preceding->name.empty() && base::TrimWhitespaceASCII(preceding->text, base::TRIM_ALL).empty()) continue;
        const auto tag = preceding->Local();
        if (Namespace(preceding->uri) != W ||
            (tag != "bookmarkStart" && tag != "permStart" && !tag.ends_with("RangeStart"))) break;
        pos = it;
      }
      return pos;
    };
    const auto first = locate(start_node);
    const auto middle = locate(middle_node);
    const auto end = locate(end_node);
    if (first >= middle || middle >= end) return false;
    // Rotating two intact ranges preserves tables, paragraph section breaks and
    // relationship IDs. Refuse a cut through a paired annotation or field.
    auto complete = [&](auto begin, auto finish) {
      std::map<std::pair<std::string, std::string>, int> ranges;
      int fields = 0;
      auto visit = [&](auto&& self, Node& n) -> bool {
        if (Namespace(n.uri) == W) {
          const auto tag = n.Local();
          if (tag == "fldChar") {
            const auto type = Val(&n, "fldCharType");
            if (type == "begin") ++fields;
            if (type == "end" && --fields < 0) return false;
          } else if (tag == "bookmarkStart" || tag == "bookmarkEnd" ||
                     tag == "permStart" || tag == "permEnd" || tag.ends_with("RangeStart") || tag.ends_with("RangeEnd")) {
            const bool start = tag.ends_with("Start");
            auto& count = ranges[{std::string(tag.substr(0, tag.size() - (start ? 5 : 3))), Val(&n, "id")}];
            count += start ? 1 : -1;
            if (count < 0) return false;
          }
        }
        for (const auto& child : n.children) if (!self(self, *child)) return false;
        return true;
      };
      for (auto it = begin; it != finish; ++it) if (!visit(visit, **it)) return false;
      return fields == 0 && std::ranges::all_of(ranges, [](const auto& entry) { return entry.second == 0; });
    };
    if (!complete(first, middle) || !complete(middle, end)) return false;
    std::rotate(first, middle, end);
    modified.insert(package->main);
  }
  auto property_fields = [&](const auto& story) {
    return std::ranges::any_of(story, [&](const Block& block) {
      return std::ranges::any_of(block.runs, [&](const Run& run) {
        return run.property_result && (editable || (doc->filling_forms && (run.property_result->form_clock || run.property_result->form_calculation)));
      });
    });
  };
  doc->has_property_fields = !package->signed_package && !doc->track_revisions &&
      (property_fields(doc->blocks) || std::ranges::any_of(doc->word_stories, [&](const auto& story) { return property_fields(story.second); }));
  doc->can_update_contents = editable && !package->signed_package && !doc->track_revisions && !contents.empty();
  doc->can_update_index = editable && !package->signed_package && !doc->track_revisions &&
      !unsupported_index && (!indexes.empty() || (!has_locked_index && !doc->index_entries.empty()));
  if (edits.index_pages && (!doc->can_update_index || !UpdateIndex(*this, body, *edits.index_pages))) return false;
  if (edits.toc) {
    if (!doc->can_update_contents || edits.toc->pages.size() != doc->blocks.size()) return false;
    std::set<int> ids;
    if (edits.toc->entire) CollectIds(root, ids);
    int next_id = 0;
    for (const auto& field : contents)
      if (!UpdateContentsField(*this, body, field, *edits.toc, formatting, ids, next_id)) return false;
    if (edits.toc->entire) modified.insert(package->main);
  }
  return true;
}

bool Model::WriteWordField(Node* leaf, const Run& run, const std::u16string& value) {
  const bool generated = !run.field_code.empty();
  if (generated && leaf->Is(W, "fldSimple")) leaf = leaf->Add("r")->Add("t");
  else if (generated && leaf->Is(W, "fldChar") && Val(leaf, "fldCharType") == "end" &&
           leaf->parent && leaf->parent->Is(W, "r")) {
    auto* container = leaf->parent.get();
    if (run.missing_field_separator) SetWordAttribute(container->Add("fldChar", leaf), "fldCharType", "separate");
    leaf = container->Add("t", leaf);
  }
  if (!leaf->Is(W, "t") && !(run.text_reference && leaf->Is(W, "instrText"))) return false;
  if (auto source = ref_format_sources.find(leaf); source != ref_format_sources.end()) {
    auto* owner = leaf->parent.get();
    if (!owner || !owner->Is(W, "r") || !owner->parent) return false;
    auto* source_props = source->second->First(W, "rPr");
    auto props = source_props ? source_props->Clone() : nullptr;
    if (std::ranges::none_of(owner->children, [&](const auto& child) {
          return child.get() != leaf && !child->Is(W, "rPr") && !child->name.starts_with('#');
        })) {
      if (source->second != owner) {
        if (auto* old = owner->First(W, "rPr")) owner->Take(old);
        if (props) owner->Insert(std::move(props), leaf);
      }
    } else {
      // Keep other leaves (including field delimiters) in their original style.
      auto* paragraph = owner->parent.get();
      auto* after = owner->Next();
      auto* styled = paragraph->Insert(owner->Clone(false), after);
      if (props) styled->Insert(std::move(props));
      auto* following = leaf->Next();
      styled->Insert(owner->Take(leaf));
      if (following) {
        auto* tail = paragraph->Insert(owner->Clone(false), after);
        if (auto* pr = owner->First(W, "rPr")) tail->Insert(pr->Clone());
        while (following) {
          auto* next = following->Next();
          tail->Insert(owner->Take(following));
          following = next;
        }
      }
    }
  }
  leaf->SetText(base::UTF16ToUTF8(value), true);
  return true;
}

void Model::StampRevision(Node* change) {
  if (!next_revision_id) {
    CollectIds(package->Part(package->main), revision_ids);
    for (const auto& [id, link] : links) {
      if (link.Is("header") || link.Is("footer") || link.Is("footnotes") || link.Is("endnotes") || link.Is("comments"))
        if (auto* part = package->Part(link.target)) CollectIds(part, revision_ids);
    }
  }
  while (revision_ids.contains(next_revision_id)) ++next_revision_id;
  SetWordAttribute(change, "id", base::NumberToString(next_revision_id++));
  SetWordAttribute(change, "author", "crOffice");
}

bool Model::WriteRichBindings() {
  using Key = std::pair<Node*, std::string>;
  std::map<Key, Node*> sources;
  for (auto& [control, rich] : rich_controls) {
    auto* content = control->First(W, "sdtContent");
    if (!RichParagraphs(content, false)) return false;
    rich.changed = CopyRichParagraphs(content, rich.body);
    if (!rich.changed) continue;
    auto bytes = rich.payload->Serialize();
    auto [it, first] = sources.emplace(Key{rich.target.element.get(), rich.target.attribute}, content);
    if (!first && rich.target.Value() != bytes) return false;
    if (rich.target.attribute.empty()) rich.target.element->SetText(std::move(bytes));
    else rich.target.element->SetAttr(rich.target.attribute, std::move(bytes), rich.target.uri);
    modified.insert(rich.target.part);
  }
  for (auto& [control, rich] : rich_controls) {
    auto source = sources.find({rich.target.element.get(), rich.target.attribute});
    if (source == sources.end()) continue;
    auto* props = control->First(W, "sdtPr");
    if (auto* showing = props->First(W, "showingPlcHdr")) props->Take(showing);
    if (!rich.changed) CopyRichParagraphs(source->second, control->First(W, "sdtContent"), &removed_form_controls);
  }
  return true;
}

bool Model::UpdateWord(Binding& binding, const Block& block, const BlockEdit& edit) {
  if (!binding.joined_paragraphs.empty() || edit.paragraphs.empty()) return false;
  if (block.permission_range) {
    const auto& paragraph = edit.paragraphs.front();
    if (edit.cell_fill || edit.cell_alignment || !edit.tables.empty() || edit.paragraphs.size() != 1 ||
        !paragraph.alignment.empty() || !paragraph.properties.empty() || paragraph.cell_mark_format) return false;
  }
  if (edit.cell_fill || edit.cell_alignment) {
    Node* cell = binding.container;
    while (cell && !cell->Is(W, "tc")) cell = cell->parent;
    if (!cell) return false;
    auto* props = cell->First(W, "tcPr");
    if (!props) props = cell->Add("tcPr", cell->children.empty() ? nullptr : cell->children.front().get());
    if (edit.cell_alignment) {
      if (doc->track_revisions && doc->track_formatting && !props->First(W, "tcPrChange")) {
        auto previous = props->Clone();
        auto* change = props->Add("tcPrChange");
        StampRevision(change);
        change->Insert(std::move(previous));
      }
      SetWordCellAlignment(props, *edit.cell_alignment);
    }
    if (edit.cell_fill) {
      if (auto* old = props->First(W, "shd")) props->Take(old);
      auto* shading = Property(props, "shd", " noWrap tcMar textDirection tcFitText vAlign hideMark headers cellIns cellDel cellMerge tcPrChange ");
      SetWordValue(shading, "clear");
      SetWordAttribute(shading, "fill", base::StringPrintf("%06X", *edit.cell_fill));
    }
  }
  const auto& runs = edit.runs;
  auto table = edit.tables.begin();
  auto write_tables = [&](Node* paragraph, size_t index) {
    if (table == edit.tables.end() || table->after_paragraph != index) return true;
    Node* before = paragraph->Next();
    while (table != edit.tables.end() && table->after_paragraph == index) {
      if (table->paragraphs.empty()) return false;
      if (!WriteTable(*this, before, paragraph->parent, *table,
                      std::max(1, table->paragraphs.front().table_width) * 15)) return false;
      ++table;
    }
    return true;
  };
  if (runs == block.original && edit.paragraphs.size() == 1) {
    WriteParagraphProperties(binding.container, edit.paragraphs.front(), this);
    return write_tables(binding.container, 0) && table == edit.tables.end();
  }
  if (binding.leaves.empty()) binding.leaves.push_back(binding.container->Add("r")->Add("t"));
  size_t index = 0;
  std::vector<std::pair<Node*, std::string>> breaks;
  std::string style = block.style;
  for (size_t i = 0; i < binding.leaves.size(); ++i) {
    size_t start = index;
    while (index < runs.size() && runs[index].origin == i) ++index;
    if (start == index) return false;
    const Run& original = block.original[i];
    if (block.permission_text_only) {
      for (size_t j = start; j < index; ++j)
        if (runs[j].split_style || ChangedFormatting(runs[j], original)) return false;
    }
    if (original.permission_locked) {
      if (index != start + 1 || !runs[start].permission_locked || runs[start].text != original.text) return false;
      continue;
    }
    if (original.word_field_cache) {
      if (index != start + 1 || !runs[start].word_field_cache || edit.paragraphs.size() != 1) return false;
      continue;
    }
    if (index == start + 1) {
      if (runs[start] == original) continue;
      // A fresh parse has different caption metadata. Preserve the field XML
      // and any just-refreshed result when another run in this story changed.
      if (original.caption && runs[start].caption && runs[start].text == original.text &&
          !runs[start].split_style && !ChangedFormatting(runs[start], original)) continue;
    }
    Node* leaf = binding.leaves[i];
    Node* run = leaf->parent;
    auto keeps_leaf = [&](const Run& edited) {
      return (edited.source_break && original.source_break && edited.text == u"\n") ||
             (!edited.symbol_font.empty() && leaf->Is(W, "sym") && edited.text == original.text);
    };
    bool styled = doc->track_revisions;
    for (size_t j = start; j < index; ++j)
      styled |= runs[j].cleared_word_base || runs[j].edited_bookmark || runs[j].split_style.has_value() || runs[j].properties != Run::Properties::kLeaf ||
                ChangedFormatting(runs[j], original);
    if (!styled) {
      for (size_t j = start; j < index; ++j) {
        if (keeps_leaf(runs[j]))
          run->Insert(leaf->Clone(), leaf);
        else
          WriteText(run, leaf, runs[j].text);
      }
      run->Take(leaf);
      continue;
    }
    Node* props = run->First(W, "rPr");
    Node* container = run->parent;
    auto head = run->Clone(false);
    if (props) head->Insert(props->Clone());
    std::vector<Node*> preceding;
    for (const auto& c : run->children) {
      if (c.get() == leaf) break;
      if (c.get() != props) preceding.push_back(c.get());
    }
    if (!preceding.empty()) {
      for (Node* c : preceding) head->Insert(run->Take(c));
      container->Insert(std::move(head), run);
    }
    if (doc->track_revisions) {
      if (!WriteTrackedLeaf(*this, binding.container, leaf, original, base::span(runs).subspan(start, index - start),
                       block, style, breaks)) return false;
      run->Take(leaf);
      continue;
    }
    for (size_t j = start; j < index; ++j) {
      if (runs[j].split_style) {
        const auto& next = *runs[j].split_style;
        Node* span = container->Insert(run->Clone(false), run);
        breaks.emplace_back(span->Add("br"), next);
        if (!next.empty()) style = next;
        continue;
      }
      if (runs[j].text.empty()) continue;
      Node* span = container->Insert(run->Clone(false), run);
      const Run* inherited = &original;
      Node* direct = props;
      if (runs[j].properties == Run::Properties::kMark) {
        direct = First(binding.container->First(W, "pPr"), W, "rPr");
        inherited = &block.mark;
      } else if (runs[j].properties == Run::Properties::kParagraphStyle) {
        direct = nullptr;
        auto it = doc->paragraph_styles.find(style);
        inherited = it == doc->paragraph_styles.end() ? &block.mark : &it->second.mark;
      }
      if (runs[j].cleared_word_base) {
        direct = nullptr;
        inherited = runs[j].cleared_word_base.get();
      }
      auto* formatting = direct ? span->Insert(direct->Clone()) : span->Add("rPr");
      if (runs[j].cleared_word_base && !inherited->character_style.empty())
        SetWordValue(formatting->Add("rStyle"), inherited->character_style);
      if (direct && runs[j].properties == Run::Properties::kMark) {
        // Paragraph-mark revision tags do not belong to a text run's rPr.
        std::erase_if(formatting->children, [](const auto& child) {
          return child->Is(W, "ins") || child->Is(W, "del") || child->Is(W, "moveFrom") ||
                 child->Is(W, "moveTo") || child->Is(W, "rPrChange");
        });
      }
      WriteRunFormatting(formatting, runs[j], *inherited);
      if (keeps_leaf(runs[j]) || (runs[j].cleared_word_base && runs[j].text == original.text))
        span->Insert(leaf->Clone());
      else
        WriteText(span, nullptr, runs[j].text);
      if (!WriteWordLink(*this, span, runs[j])) return false;
    }
    run->Take(leaf);
  }
  // All leaf edits precede structural splits, so tracked nodes remain stable.
  if (edit.paragraphs.size() != breaks.size() + 1) return false;
  Node* paragraph = binding.container;
  size_t paragraph_index = 0;
  for (const auto& [marker, next] : breaks) {
    Node* right = SplitParagraph(marker, next);
    if (!right) return false;
    if (!write_tables(paragraph, paragraph_index)) return false;
    if (doc->track_revisions) {
      auto* props = paragraph->First(W, "pPr");
      if (!props) props = paragraph->Add("pPr", paragraph->children.empty() ? nullptr : paragraph->children.front().get());
      auto* mark = Property(props, "rPr", " sectPr pPrChange ");
      StampRevision(Property(mark, "ins", " del moveFrom moveTo rPrChange "));
    }
    WriteParagraphProperties(paragraph, edit.paragraphs[paragraph_index], this);
    ++paragraph_index;
    paragraph = right;
  }
  WriteParagraphProperties(paragraph, edit.paragraphs.back(), this);
  return index == runs.size() && write_tables(paragraph, paragraph_index) && table == edit.tables.end();
}
}  // namespace croffice::ooxml
