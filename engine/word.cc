#include "crOffice/engine/model.h"
#include "crOffice/engine/word_fonts.h"

#include "base/containers/adapters.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>

#include "third_party/skia/include/core/SkPathBuilder.h"
#include <tuple>

#include "base/i18n/case_conversion.h"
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
  raw_ptr<Node> root = nullptr;
  std::map<std::string, std::string> fonts;
  std::map<std::string, uint32_t> colors;
  std::vector<double> line_widths;
};

WordTheme ReadTheme(Node* theme, Node* mapping, const std::string& east_asian, const std::string& bidi) {
  WordTheme result;
  result.root = theme;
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

void RunProps(Node* props, bool style, Run& run, const WordTheme& theme) {
  if (!props) return;
  for (auto [tag, flag] : {std::pair{"b", &run.bold}, {"bCs", &run.complex_bold}, {"i", &run.italic}, {"iCs", &run.complex_italic}, {"caps", &run.all_caps}, {"smallCaps", &run.small_caps}, {"vanish", &run.hidden}, {"strike", &run.strike}}) {
    if (auto* value = props->First(W, tag)) {
      bool enable = On(Val(value));
      *flag = style ? *flag != enable : enable;
    }
  }
  if (auto* value = props->First(W, "dstrike")) {
    run.double_strike = On(Val(value));
    if (run.double_strike) run.strike = false;
  } else if (run.strike && props->First(W, "strike")) run.double_strike = false;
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
    run.underline = Run::ParseUnderline(Val(u)).value_or(Run::Underline::kSingle);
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
  if (!language.empty()) run.korean_language = base::StartsWith(language, "ko", base::CompareCase::INSENSITIVE_ASCII);
  if (!language.empty()) run.chinese_language = base::StartsWith(language, "zh", base::CompareCase::INSENSITIVE_ASCII);
  if (auto* cs = props->First(W, "cs")) run.complex_script = On(Val(cs));
  if (auto* rtl = props->First(W, "rtl")) run.rtl = On(Val(rtl));
  const int size = (run.complex_script || run.rtl) && run.complex_half_points
      ? run.complex_half_points : run.half_points;
  if (size) run.size = std::clamp((size * 2 + 1) / 3, 1, 512);
}
CellBorder ReadWordBorder(Node* line, const WordTheme& theme);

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
      if (auto* border = borders->First(W, names[side])) {
        auto& item = edges[side];
        item.edge = ReadWordBorder(border, theme);
        item.space = Units(Val(border, "space"), 1, 0, 0, 31);
        item.style = Val(border);
        item.shadow = !Val(border, "shadow").empty() && On(Val(border, "shadow"));
        item.frame = !Val(border, "frame").empty() && On(Val(border, "frame"));
      }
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
  if (auto* mirror = First(props, W, "mirrorIndents")) block.mirror_indents = On(Val(mirror));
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
      const int pos = static_cast<int>(std::round(twips / 15.));
      const auto type = Val(tab);
      using Tab = ParagraphFormat::TabStop;
      if (type == "clear") {
        block.tabs.erase(twips);
        if (block.list_tab == pos) block.list_tab = 0;
        continue;
      }
      if (type == "num") block.list_tab = pos;
      Tab::Alignment alignment;
      if (type == "start" || type == "left" || type == "num") alignment = Tab::kStart;
      else if (type == "end" || type == "right") alignment = Tab::kEnd;
      else if (type == "center") alignment = Tab::kCenter;
      else if (type == "decimal") alignment = Tab::kDecimal;
      else continue;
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

struct Styles {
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
    base.kerning_threshold = INT_MAX;
    base.family = base.high_ansi_family = base.east_asian_family = base.complex_family = "Times New Roman";
    auto* defaults = First(root, W, "docDefaults");
    RunProps(First(First(defaults, W, "rPrDefault"), W, "rPr"), false, base, theme);
    paragraph_defaults = First(First(defaults, W, "pPrDefault"), W, "pPr");
    if (!root) return;
    for (auto* style : root->All(W, "style")) {
      auto id = Val(style, "styleId");
      by_id.emplace(id, style);
      if (Val(style, "type") != "paragraph") continue;
      paragraph_names.try_emplace(StyleKey(id), id);
      paragraph_names.try_emplace(StyleKey(Val(style->First(W, "name"))), id);
      for (const auto& alias : base::SplitString(Val(style->First(W, "aliases")), ",", base::TRIM_WHITESPACE, base::SPLIT_WANT_NONEMPTY))
        paragraph_names.try_emplace(StyleKey(alias), id);
      if (!Val(style, "default").empty() && On(Val(style, "default")))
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
        auto name = base::ToLowerASCII(Val((*it)->First(W, "name")));
        if (name.size() == 9 && name.starts_with("heading ") && name[8] >= '1' && name[8] <= '9') {
          block->heading_style = true;
          if (block->outline == 9) block->outline = name[8] - '1';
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
      block.default_tab = default_tab;
      block.compression = compression;
      block.justify_soft_breaks = justify_soft_breaks;
      block.balance_space_width = balance_space_width;
      block.fixed_auto_spacing = fixed_auto_spacing;
      block.embedded_fonts = embedded_fonts;
      block.hyphen_zone = hyphen_zone;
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
      auto abstract = abstracts.find(Val(num->second->First(W, "abstractNumId")));
      if (abstract != abstracts.end()) {
        for (auto* level : abstract->second->All(W, "lvl")) {
          int i = Units(Val(level, "ilvl"), 1, -1, -1, 9);
          if (i >= 0 && i < 9) levels[i].first = level;
        }
        for (auto* over : num->second->All(W, "lvlOverride")) {
          int i = Units(Val(over, "ilvl"), 1, -1, -1, 9);
          if (i < 0 || i >= 9) continue;
          if (auto* replacement = over->First(W, "lvl")) levels[i].first = replacement;
          levels[i].second = over->First(W, "startOverride");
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
        definition.start = Units(Val(start ? start : level->First(W, "start")), 1, 0, 0, INT_MAX);
        definition.format = Val(level->First(W, "numFmt"));
        definition.pattern = base::UTF8ToUTF16(Val(level->First(W, "lvlText")));
        definition.restart = Units(Val(level->First(W, "lvlRestart")), 1, i, 0, 9);
        if (definition.restart > i) definition.restart = i;
        definition.legal = level->First(W, "isLgl") && On(Val(level->First(W, "isLgl")));
      }
    }
    Node* level = levels[block.level].first;
    ParagraphProps(level->First(W, "pPr"), block, theme);
    block.list_suffix = Val(level->First(W, "suff"));
    block.list_alignment = Val(level->First(W, "lvlJc"));
    block.list_marker = inherited;
    RunProps(level->First(W, "rPr"), false, block.list_marker, theme);
    block.list_marker.chinese_charset = chinese_fonts.contains(block.list_marker.east_asian_family);
  }

  std::map<int, std::array<std::pair<Node*, Node*>, 9>> list_sources;
  std::set<std::string> chinese_fonts;
  std::map<std::string, Node*> abstracts;
  std::map<int, Node*> numbers;
  std::shared_ptr<WordFonts> embedded_fonts;
  WordTheme theme;
  std::string integral_limits, nary_limits;
  std::string math_family = "Cambria Math", math_alignment = "centerGroup";
  mutable std::map<std::string, std::string> math_fonts;
  const std::string& ResolveMathFont(const std::string& name) const {
    auto [it, inserted] = math_fonts.try_emplace(name);
    if (inserted) it->second = WordFonts::MathFamily(embedded_fonts.get(), name);
    return it->second;
  }
  Run base;
  ParagraphFormat::Compression compression = ParagraphFormat::Compression::kNone;
  bool justify_soft_breaks = true, balance_space_width = false;
  int default_tab = 48;
  bool fixed_auto_spacing = false;
  float hyphen_zone = 0;
  bool auto_hyphenation = false, hyphenate_caps = true;
  char16_t decimal_symbol = u'.';
  raw_ptr<Node> paragraph_defaults = nullptr;
  std::string default_paragraph;
  std::map<std::string, Node*> by_id;
  std::map<std::u16string, std::string> paragraph_names;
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
  std::vector<Node*> shapes;
};

void CollectWordObjects(Node* node, InlineObjects& objects) {
  if ((node->uri == "urn:schemas-microsoft-com:vml" && node->Local() == "shape") ||
      (node->uri == kWps && node->Local() == "wsp"))
    objects.shapes.push_back(node);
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

std::map<std::string, std::string> ShapeStyle(Node* shape);
double ShapeUnit(std::string_view value, double fallback);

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

void ReadPicture(Model& model, Node* drawing, size_t before_run, Block& block, int position, const WordTheme& theme) {
  Node* shape = DrawingChild(drawing, "inline",
      "http://schemas.openxmlformats.org/drawingml/2006/wordprocessingDrawing",
      "http://purl.oclc.org/ooxml/drawingml/wordprocessingDrawing");
  const bool floating = !shape;
  if (floating) shape = DrawingChild(drawing, "anchor",
      "http://schemas.openxmlformats.org/drawingml/2006/wordprocessingDrawing",
      "http://purl.oclc.org/ooxml/drawingml/wordprocessingDrawing");
  if (!shape) return;
  Node* data = First(First(shape, A, "graphic"), A, "graphicData");
  Node* pic = DrawingChild(data, "pic", "http://schemas.openxmlformats.org/drawingml/2006/picture",
                           "http://purl.oclc.org/ooxml/drawingml/picture");
  auto* reference = First(data, Ns::kChart, "chart");
  auto* diagram_ids = DrawingChild(data, "relIds", "http://schemas.openxmlformats.org/drawingml/2006/diagram",
                                   "http://purl.oclc.org/ooxml/drawingml/diagram");
  if (!pic && !reference && !diagram_ids) return;
  Node* fill = pic ? DrawingChild(pic, "blipFill", pic->uri) : nullptr;
  Node* blip = First(fill, A, "blip");
  std::string target;
  std::shared_ptr<OfficeChart> chart;
  if (reference) {
    chart = ReadChart(model, model.links, reference, [&](Node* fill, size_t accent) -> std::optional<uint32_t> {
      if (fill) return ShapePaint(nullptr, fill, theme);
      auto it = theme.colors.find("accent" + std::to_string(accent + 1));
      return it == theme.colors.end() ? std::nullopt : std::optional(SK_ColorBLACK | it->second);
    });
    if (!chart) return;
  } else if (pic) {
    auto rel = model.links.find(Attr(blip, "embed", Ns::kOfficeRel));
    if (rel == model.links.end() || !rel->second.Is("image")) return;
    target = rel->second.target;
    auto type = model.package->Type(target);
    if (type != "image/png" && type != "image/gif" && type != "image/jpeg" && type != "image/wmf" &&
        type != "image/x-wmf" && type != "image/emf" && type != "image/x-emf") return;
  }
  Node* extent = DrawingChild(shape, "extent", shape->uri);
  gfx::Size size(Units(Attr(extent, "cx"), 9525, 0, 0, 8192),
                 Units(Attr(extent, "cy"), 9525, 0, 0, 8192));
  if (size.IsEmpty()) return;
  InlinePicture image{target, size, base::UTF8ToUTF16(Attr(DrawingChild(shape, "docPr", shape->uri), "descr")),
                      before_run, PictureSource(fill)};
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
  object.image = std::move(image);
  auto axis = [&](const char* tag, FloatingPicture::Axis& axis) {
    auto* pos = child(shape, tag);
    axis.relative = Attr(pos, "relativeFrom");
    axis.align = Value(child(pos, "align"));
    axis.offset = Units(Value(child(pos, "posOffset")), 9525, 0, -100000, 100000);
  };
  axis("positionH", object.horizontal);
  axis("positionV", object.vertical);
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

std::string ExtensionAttribute(Node* node, std::string_view uri, std::string_view local) {
  if (!node) return {};
  for (const auto& attr : node->attrs) {
    auto name = std::string_view(attr.name);
    if (attr.uri == uri && name.substr(name.rfind(':') + 1) == local) return attr.value;
  }
  return {};
}

void ReadCommentBody(Node* node, WordComment& comment, std::string& paragraph, bool& first) {
  if (node->Is(W, "p")) {
    if (!first) comment.text += u'\n';
    first = false;
    paragraph = ExtensionAttribute(node, "http://schemas.microsoft.com/office/word/2010/wordml", "paraId");
  } else if (node->Is(W, "t")) {
    comment.text += base::UTF8ToUTF16(node->Value());
    return;
  } else if (node->Is(W, "tab")) comment.text += u'\t';
  else if (node->Is(W, "br") || node->Is(W, "cr")) comment.text += u'\n';
  else if (node->Is(W, "del") || node->Is(W, "moveFrom")) return;
  if (IsAlternate(*node)) {
    if (auto* branch = SelectBranch(*node)) ReadCommentBody(branch, comment, paragraph, first);
    return;
  }
  for (const auto& child : node->children) ReadCommentBody(child.get(), comment, paragraph, first);
}

void ReadCommentThreads(Model& model, Node* comments, Node* extension) {
  if (!comments || !comments->Is(W, "comments")) return;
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
    entry.content.author = base::UTF8ToUTF16(Val(item, "author"));
    std::string paragraph;
    bool first = true;
    ReadCommentBody(item, entry.content, paragraph, first);
    if (!paragraph.empty()) paragraphs.emplace(base::ToUpperASCII(paragraph), entries.size() - 1);
  }
  constexpr std::string_view ns = "http://schemas.microsoft.com/office/word/2012/wordml";
  if (extension && extension->uri == ns && extension->Local() == "commentsEx") {
    for (const auto& ex : extension->children) {
      if (ex->uri != ns || ex->Local() != "commentEx") continue;
      auto child = paragraphs.find(base::ToUpperASCII(ExtensionAttribute(ex.get(), ns, "paraId")));
      auto parent = paragraphs.find(base::ToUpperASCII(ExtensionAttribute(ex.get(), ns, "paraIdParent")));
      if (child == paragraphs.end() || parent == paragraphs.end() || child == parent || entries[child->second].is_reply) continue;
      entries[parent->second].replies.push_back(child->second);
      entries[child->second].is_reply = true;
    }
  }
  for (size_t root = 0; root < entries.size(); ++root) {
    if (entries[root].is_reply) continue;
    auto thread = std::make_shared<WordCommentThread>();
    std::vector<std::pair<size_t, size_t>> pending{{root, 0}};
    while (!pending.empty()) {
      auto [index, depth] = pending.back();
      pending.pop_back();
      auto& item = entries[index];
      item.content.depth = depth;
      model.comment_threads.emplace(item.id, thread);
      thread->push_back(std::move(item.content));
      for (auto reply : base::Reversed(item.replies)) pending.emplace_back(reply, depth + 1);
    }
  }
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
  if (!name.empty() && model.doc->bookmarks.try_emplace(name, position).second && !id.empty())
    model.open_bookmarks[id] = name;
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
  size_t form_result_id = SIZE_MAX;
  std::shared_ptr<WordFormChoices> text_input;
  bool has_cached_text = false;
  std::shared_ptr<size_t> reference_length;
  std::string button_target;
  bool button_displayed = false, macro_button = false, suppress_button = false;
  std::vector<std::pair<size_t, size_t>> hidden_instruction;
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

void SetWordLink(Block& block, Run& run, std::string target) {
  if (block.link_targets.empty() || block.link_targets.back() != target)
    block.link_targets.push_back(std::move(target));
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
  if (words.size() > 1 && base::EqualsCaseInsensitiveASCII(words.front(), "GOTOBUTTON"))
    field.button_target = words[1];
  if (words.size() > 1 && base::EqualsCaseInsensitiveASCII(words.front(), "MACROBUTTON")) {
    field.macro_button = true;
    field.suppress_button = nested;
  }
}

void FinishFieldButton(WordField& field, Block& block, Binding& binding, const Run& style) {
  if ((field.button_target.empty() && !field.macro_button) || field.suppress_button || field.button_displayed || style.hidden) return;
  auto words = FieldTokens(field.instruction);
  std::u16string label;
  size_t previous_end = 0;
  for (size_t i = 2; i < words.size(); ++i) {
    if (words[i].starts_with('\\')) {
      if (!field.macro_button) break;
      if (words[i] == "\\*" || words[i] == "\\#" || words[i] == "\\@") ++i;
      previous_end = 0;
      continue;
    }
    const size_t at = words[i].data() - field.instruction.data();
    const size_t end = at + words[i].size();
    std::string visible;
    for (size_t j = at; j < end; ++j) {
      if (std::ranges::none_of(field.hidden_instruction, [j](auto span) { return span.first <= j && j < span.second; }))
        visible += field.instruction[j];
    }
    if (visible.empty()) continue;
    if (!label.empty()) {
      const auto between = std::string_view(field.instruction).substr(previous_end, at - previous_end);
      if (previous_end && between.find_first_not_of(base::kWhitespaceASCII) == between.npos)
        label += base::UTF8ToUTF16(between);
      else label += u' ';
    }
    label += base::UTF8ToUTF16(visible);
    previous_end = end;
  }
  if (label.empty()) return;
  Run run = style;
  run.text = std::move(label);
  run.field_content = true;
  if (!field.macro_button) SetWordLink(block, run, field.button_target);
  block.runs.push_back(std::move(run));
  binding.leaves.push_back(field.start.get());
}

void SetExternalLink(Block& block, Run& run, const std::string& address, const std::string& anchor) {
  if (auto link = ExternalOfficeLink(address, anchor); !link.empty()) SetWordLink(block, run, std::move(link));
}

void ReadCaptionField(const Styles& styles, WordField& field) {
  const auto tokens = FieldTokens(field.instruction);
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
    if (found == styles.paragraph_names.end()) return;
    parsed->target = found->second;
  }
  bool formatted = false;
  for (size_t j = 2; j < tokens.size(); ++j) {
    const auto option = base::ToLowerASCII(tokens[j]);
    if (option == "\\s" && style) parsed->number_only = true;
    else if (option == "\\l" && style) parsed->last_on_page = true;
    else if (option == "\\s" && !style) {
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
    run.field_code = field.caption->style_ref ? "STYLEREF" : "SEQ";
    run.sequence_result = run.text;
  }
}

void AddMissingCaptionResult(Model& model, const WordField& field, Node* anchor, Block& block, Binding& binding, const Run& style) {
  if (!field.caption || field.emitted || style.hidden) return;
  auto& run = block.runs.emplace_back(style);
  run.text.clear();
  BindCaptionField(field, run);
  run.field_content = true;
  run.missing_field_separator = !field.result;
  if (model.page_story && field.caption->style_ref && !field.locked)
    model.story_section_fields.emplace(anchor, field.start.get());
  binding.leaves.push_back(anchor);
  block.editable = false;
}

bool WritableForm(Model& model, Node* node) {
  if (!model.bind_form_fields || !model.move_ranges.empty()) return false;
  for (; node; node = node->parent) {
    if (node->Is(W, "body")) return true;
    if (node->Is(W, "sdt")) {
      auto* pr = node->First(W, "sdtPr");
      auto lock = Val(First(pr, W, "lock"));
      if (lock == "sdtContentLocked" || lock == "contentLocked") return false;
      if (pr && std::ranges::any_of(pr->children, [](const auto& child) { return child->Local() == "dataBinding"; })) return false;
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
  model.form_bindings.push_back({properties});
  return object.checkbox_id;
}

constexpr std::string_view kWord14 = "http://schemas.microsoft.com/office/word/2010/wordml";
Node* Word14Child(Node* node, std::string_view name) {
  if (node) for (const auto& child : node->children)
    if (child->uri == kWord14 && child->Local() == name) return child.get();
  return nullptr;
}

bool ReadContentCheckbox(Model& model, Node* control, Block& block, const Run& style, const Styles& styles,
                         Node* paragraph = nullptr) {
  auto* pr = control->First(W, "sdtPr");
  auto* box = Word14Child(pr, "checkbox");
  if (!box) return false;
  auto* content = control->First(W, "sdtContent");
  if (!content) return false;
  if (paragraph) {
    for (const auto& child : content->children)
      if (!child->name.empty() && child.get() != paragraph) return false;
    content = paragraph;
  }
  // Keep rich/revised content and its original XML when a control is not a simple glyph.
  Node* glyph = nullptr;
  for (const auto& child : content->children) {
    if (child->name.empty() || (paragraph && child->Is(W, "pPr"))) continue;
    if (!child->Is(W, "r")) return false;
    for (const auto& leaf : child->children) {
      if (leaf->name.empty() || leaf->Is(W, "rPr")) continue;
      if (glyph || (!leaf->Is(W, "t") && !leaf->Is(W, "sym"))) return false;
      glyph = leaf.get();
    }
  }
  if (!glyph) return false;
  Run appearance = style;
  auto* props = glyph->parent->First(W, "rPr");
  styles.Apply(Val(First(props, W, "rStyle")), appearance, nullptr);
  RunProps(props, false, appearance, styles.theme);
  block.editable = false;
  if (appearance.hidden) return true;
  auto choices = std::make_shared<WordFormChoices>();
  choices->size = appearance.size > 0 ? appearance.size : 16;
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
  auto& object = block.pictures.emplace_back();
  object.before_run = block.runs.size();
  object.checkbox = value.value();
  object.form_selection = value.value();
  object.form_choices = choices;
  object.rule_rgb = appearance.rgb.value_or(0);
  object.description = base::UTF8ToUTF16(Val(First(pr, W, "alias")));
  if (WritableForm(model, control)) {
    BindForm(model, object, box, value);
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
    if ((!type.empty() && type != "regular") || !Val(First(box, W, "format")).empty()) return;
    choices = std::make_shared<WordFormChoices>();
    choices->text_input = true;
    choices->size = style.size > 0 ? style.size : 16;
    choices->fonts[0] = style.family;
    base::StringToSizeT(Val(First(box, W, "maxLength")), &choices->max_length);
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
    if (dropdown || text_input) field.form_result_id = id;
  }
  object.description = base::UTF8ToUTF16(Val(First(data, W, "name")));
  object.before_run = block.runs.size();
  const int side = Units(Val(First(box, W, "size")), 1.5, style.size > 0 ? style.size : 16, 1, 512);
  object.size = gfx::Size(side, side);
  object.rule_rgb = style.rgb.value_or(0);
}

void FinishFormText(Model& model, WordField& field) {
  if (!field.text_input || field.form_result_id == SIZE_MAX) return;
  auto& form = model.doc->checkboxes[field.form_result_id];
  form.original.text = form.current.text = field.text_input->labels.front();
}

void ApplyField(WordField& field, Run& run, Block& block) {
  if (!field.result) return;
  if (field.caption) {
    BindCaptionField(field, run);
    field.emitted = true;
    return;
  }
  const auto tokens = FieldTokens(field.instruction);
  if (!tokens.empty() && base::EqualsCaseInsensitiveASCII(tokens.front(), "HYPERLINK")) {
    std::string address, anchor;
    for (size_t j = 1; j < tokens.size(); ++j) {
      if (base::EqualsCaseInsensitiveASCII(tokens[j], "\\l") && j + 1 < tokens.size()) anchor = tokens[++j];
      else if ((base::EqualsCaseInsensitiveASCII(tokens[j], "\\o") || base::EqualsCaseInsensitiveASCII(tokens[j], "\\t")) && j + 1 < tokens.size()) ++j;
      else if (!tokens[j].starts_with('\\') && address.empty()) address = tokens[j];
    }
    if (!address.empty()) SetExternalLink(block, run, address, anchor);
    else if (!anchor.empty()) SetWordLink(block, run, std::move(anchor));
    return;
  }
  if (field.locked) return;
  const auto& words = tokens;
  if (words.empty()) return;
  auto code = base::ToUpperASCII(words.front());
  if (code != "PAGE" && code != "NUMPAGES" && code != "SECTIONPAGES" && code != "SECTION" && code != "PAGEREF" && code != "REF") return;
  const bool reference = code == "PAGEREF" || code == "REF";
  if (reference && words.size() < 2) return;
  bool hyperlink = false;
  for (size_t i = reference ? 2 : 1; i < words.size(); ++i) {
    if (reference && base::EqualsCaseInsensitiveASCII(words[i], "\\h")) {
      hyperlink = true;
      continue;
    }
    if (words[i] == "\\#" && code == "SECTIONPAGES") {
      if (++i == words.size() || run.field_min_digits) return;
      auto picture = words[i];
      if (picture.size() >= 2 && picture.front() == '"' && picture.back() == '"')
        picture = picture.substr(1, picture.size() - 2);
      if (picture.empty() || picture.size() > 256 || picture.find_first_not_of('0') != picture.npos) return;
      run.field_min_digits = picture.size();
      continue;
    }
    if (words[i] != "\\*" || ++i == words.size()) return;
    if (words[i] == "ROMAN") run.field_number = Run::FieldNumber::kUpperRoman;
    else if (words[i] == "roman") run.field_number = Run::FieldNumber::kLowerRoman;
    else if (base::EqualsCaseInsensitiveASCII(words[i], "ARABIC")) run.field_number = Run::FieldNumber::kArabic;
    else if (!base::EqualsCaseInsensitiveASCII(words[i], "MERGEFORMAT")) return;
  }
  if (code == "SECTION") run.section_field = Run::SectionField::kNumber;
  if (code == "SECTIONPAGES") run.section_field = Run::SectionField::kPages;
  run.dirty_page_field = field.dirty && (code == "PAGE" || code == "NUMPAGES" || run.section_field != Run::SectionField::kNone);
  if (code == "REF") {
    if (!field.reference_length) field.reference_length = std::make_shared<size_t>(0);
    run.text_reference = field.reference_length;
    run.reference_offset = *field.reference_length;
    *field.reference_length += run.text.size();
  }
  run.field_code = field.emitted ? "continuation" : code;
  if (reference) {
    auto target = words[1];
    if (target.size() >= 2 && target.front() == '"' && target.back() == '"')
      target = target.substr(1, target.size() - 2);
    run.field_target = std::string(target);
    if (hyperlink && run.bookmark_link < 0 && !target.empty()) {
      if (block.link_targets.empty() || block.link_targets.back() != target)
        block.link_targets.emplace_back(target);
      run.bookmark_link = static_cast<int>(block.link_targets.size() - 1);
    }
  }
  field.emitted = true;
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
  term.kind = WordMatrix::Term::kScript;
  if (!ReadMatrixCell(node->First(math, "e"), term.base, description, styles)) return false;
  for (bool upper : {false, true}) {
    if (node->Is(math, upper ? "sSub" : "sSup")) continue;
    description += upper ? u"^(" : u"_(";
    if (!ReadMatrixCell(node->First(math, upper ? "sup" : "sub"), upper ? term.sup : term.sub, description, styles)) return false;
    description += u')';
  }
  return true;
}

bool IsMathScript(Node* node) {
  return node->Is(Ns::kMath, "sSup") || node->Is(Ns::kMath, "sSub") || node->Is(Ns::kMath, "sSubSup");
}

bool ReadFraction(Node* node, WordMatrix::Term& term, std::u16string& description, const Styles& styles) {
  constexpr auto math = Ns::kMath;
  auto type = Attr(First(First(node, math, "fPr"), math, "type"), "val", math);
  if (type.empty() || type == "bar") term.kind = WordMatrix::Term::kBar;
  else if (type == "noBar") term.kind = WordMatrix::Term::kNoBar;
  else if (type == "lin") term.kind = WordMatrix::Term::kLinear;
  else if (type == "skw") term.kind = WordMatrix::Term::kSkewed;
  else return false;
  description += u'(';
  if (!ReadMatrixCell(node->First(math, "num"), term.numerator, description, styles)) return false;
  description += u")/(";
  if (!ReadMatrixCell(node->First(math, "den"), term.denominator, description, styles)) return false;
  description += u')';
  return true;
}

bool TryReadMathObject(Node* node, WordMatrix::Term& term, std::u16string& description, const Styles& styles) {
  constexpr auto math = Ns::kMath;
  if (node->Is(math, "acc")) {
    term.kind = WordMatrix::Term::kAccent;
    auto* mark = First(node->First(math, "accPr"), math, "chr");
    term.text = mark ? base::UTF8ToUTF16(mark->Attr("val", math)) : u"̂";
    if (!ReadMatrixCell(node->First(math, "e"), term.base, description, styles)) return false;
    description += term.text;
    return true;
  }
  if (node->Is(math, "func")) {
    term.kind = WordMatrix::Term::kFunction;
    return ReadMatrixCell(node->First(math, "fName"), term.base, description, styles) &&
           ReadMatrixCell(node->First(math, "e"), term.sub, description, styles);
  }
  if (IsMathScript(node)) return ReadScript(node, term, description, styles);
  if (node->Is(math, "f")) return ReadFraction(node, term, description, styles);
  if (node->Is(math, "m") || node->Is(math, "d")) {
    const bool delimiter = node->Is(math, "d");
    term.kind = delimiter ? WordMatrix::Term::kDelimiter : WordMatrix::Term::kMatrix;
    auto* props = node->First(math, "dPr");
    auto glyph = [&](const char* key, const char16_t* fallback) {
      auto* child = First(props, math, key);
      return child ? base::UTF8ToUTF16(child->Attr("val", math)) : std::u16string(fallback);
    };
    if (delimiter) {
      term.open = glyph("begChr", u"(");
      term.separator = glyph("sepChr", u"|");
      term.close = glyph("endChr", u")");
      if (auto* grow = First(props, math, "grow")) term.grow = On(grow->Attr("val", math));
      description += term.open;
    }
    if (auto* columns = First(First(node, math, "mPr"), math, "mcs")) {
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
  if ((normal && On(normal->Attr("val", Ns::kMath))) || style == "p") return std::u16string(text);
  const bool bold = style == "b" || style == "bi";
  const bool italic = style != "b";
  const uint32_t latin = bold ? (italic ? 0x1d468 : 0x1d400) : 0x1d434;
  const uint32_t greek = bold ? (italic ? 0x1d71c : 0x1d6a8) : 0x1d6e2;
  std::u16string out;
  for (char16_t ch : text) {
    uint32_t mapped = ch;
    if (ch >= u'A' && ch <= u'Z') mapped = latin + ch - u'A';
    else if (ch >= u'a' && ch <= u'z') mapped = latin + 26 + ch - u'a';
    else if (ch >= u'Α' && ch <= u'Ω' && ch != 0x3a2) mapped = greek + ch - u'Α';
    else if (ch >= u'α' && ch <= u'ω') mapped = greek + 26 + ch - u'α';
    else if (bold && ch >= u'0' && ch <= u'9') mapped = 0x1d7ce + ch - u'0';
    else {
      constexpr std::u16string_view variants = u"∂ϵϑϰϕϱϖ";
      auto index = variants.find(ch);
      if (index != variants.npos) mapped = greek + 51 + index;
      else if (ch == u'ϴ') mapped = greek + 17;
      else if (ch == u'∇') mapped = greek + 25;
    }
    if (!bold && ch == u'h') mapped = 0x210e;
    if (!bold && ch == u'ı') mapped = 0x1d6a4;
    if (!bold && ch == u'ȷ') mapped = 0x1d6a5;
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

bool ReadMatrixCell(Node* entry, WordMatrix::Cell& cell, std::u16string& description, const Styles& styles) {
  constexpr auto math = Ns::kMath;
  if (!entry) return false;
  for (const auto& child : entry->children) {
    if (Namespace(child->uri) != math || child->Is(math, "argPr")) continue;
    auto& term = cell.emplace_back();
    if (child->Is(math, "r")) {
      term.family = MathRunFamily(child->First(W, "rPr"));
      if (!term.family.empty()) term.family = styles.ResolveMathFont(term.family);
      auto* align = First(child->First(math, "rPr"), math, "aln");
      term.alignment_point = align && On(align->Attr("val", math));
      for (auto* leaf : child->All(math, "t")) term.text += base::UTF8ToUTF16(leaf->Value());
      description += term.text;
      auto* props = child->First(math, "rPr");
      if (!entry->Is(math, "fName") || First(props, math, "sty")) term.text = MathAlphabet(term.text, props);
      continue;
    }
    if (!ReadMathObject(child.get(), term, description, styles)) cell.pop_back();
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
  if (equation->Is(math, "oMathPara")) {
    auto* local = First(equation->First(math, "oMathParaPr"), math, "jc");
    auto align = local ? local->Attr("val", math) : styles.math_alignment;
    block.alignment = block.WordAlignment(align == "left" || align == "right" ? align : "center");
    auto lines = equation->All(math, "oMath");
    if (lines.size() > 1) {
      auto value = make_object();
      value->justification = align;
      std::u16string description;
      bool valid = true;
      for (auto* line : lines) {
        if (!description.empty()) description += u'\n';
        if (!ReadMatrixCell(line, value->display_lines.emplace_back(), description, styles)) { valid = false; break; }
      }
      if (valid) { add(std::move(value), std::move(description)); return; }
    }
  }
  for (const auto& child : equation->children) {
    if (child->Is(math, "oMath")) {
      ReadMath(child.get(), inherited, styles, block, binding);
      continue;
    }
    if (child->Is(math, "r")) {
      for (auto* leaf : child->All(math, "t")) {
        auto run = inherited;
        run.family = run.high_ansi_family = run.east_asian_family = run.complex_family = styles.math_family;
        RunProps(child->First(W, "rPr"), false, run, styles.theme);
        for (auto* family : {&run.family, &run.high_ansi_family, &run.east_asian_family, &run.complex_family})
          *family = styles.ResolveMathFont(*family);
        run.text = MathAlphabet(base::UTF8ToUTF16(leaf->Value()), child->First(math, "rPr"));
        block.runs.push_back(std::move(run));
        binding.leaves.push_back(leaf);
      }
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

void ReadInline(Model& model, Node* node, const Styles& styles, const Run& inherited, Block& block,
                Binding& binding, std::vector<WordField>& fields, InlineObjects& objects) {
  for (const auto& child : node->children) {
    if (child->name.empty() || child->name.starts_with('#') || child->name.starts_with('?')) continue;
    if (IsAlternate(*child)) {
      block.editable = false;
      if (auto* branch = SelectBranch(*child))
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
    if (tag == "sdt" && fields.empty() && ReadContentCheckbox(model, child.get(), block, inherited, styles)) continue;
    if (tag == "r") {
      auto* props = child->First(W, "rPr");
      if (First(props, W, "rPrChange")) block.editable = false;
      Run style = inherited;
      styles.Apply(Val(First(props, W, "rStyle")), style, nullptr);
      RunProps(props, false, style, styles.theme);
      ReadInline(model, child.get(), styles, style, block, binding, fields, objects);
      continue;
    }
    // Leave hidden leaves in the package. Visible offsets and save bindings then
    // use the same sequence, even when a selection crosses hidden text.
    if (node->Is(W, "r") && inherited.hidden && tag != "fldChar" && tag != "instrText") continue;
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
      if (auto it = model.comment_threads.find(Val(child.get(), "id")); it != model.comment_threads.end()) {
        auto& marker = block.pictures.emplace_back();
        marker.before_run = block.runs.size();
        marker.size = gfx::Size(16, 16);
        marker.comment_id = it->first;
        marker.comment = it->second;
        const auto& root = marker.comment->front();
        marker.description = root.author.empty() ? root.text : root.author;
      }
      continue;
    }
    // A field inside the macro's display text can supply a cached argument
    // in either t or instrText. Keep it in order with the surrounding literals.
    if ((tag == "t" || tag == "instrText") && fields.size() > 1 && fields.back().result) {
      auto& parent = fields[fields.size() - 2];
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
      if (tag == "t" && !fields.empty()) {
        if (!run.text.empty()) {
          for (auto& field : fields)
            if (field.result && field.macro_button) field.button_displayed = true;
        }
        const auto& field = fields.back();
        if (model.doc->shade_word_forms && field.result && First(First(field.start, W, "ffData"), W, "textInput")) {
          const auto words = FieldTokens(field.instruction);
          run.form_shading = !words.empty() && base::EqualsCaseInsensitiveASCII(words.front(), "FORMTEXT");
        }
        ApplyField(fields.back(), run, block);
        run.toc_page = !run.field_target.empty() && !run.text_reference &&
            std::ranges::any_of(fields, [](const WordField& f) { return f.toc_separator != nullptr; });
        if (model.page_story && (run.section_field != Run::SectionField::kNone || (run.caption && run.caption->style_ref && !run.caption->locked)))
          model.story_section_fields.emplace(child.get(), fields.back().start.get());
      }
      if (button != fields.rend() && (button->result || nested_label || (&*button != &fields.back() && fields.back().result))) {
        SetWordLink(block, run, button->button_target);
        button->button_displayed = true;
      }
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
      ReadRangeBoundary(model, child.get(), {objects.start.block, objects.start.first_run + block.runs.size()});
    } else if (tag == "hyperlink") {
      Run linked = inherited;
      linked.bookmark_link = -1;
      const auto id = Attr(child.get(), "id", Ns::kOfficeRel);
      const auto anchor = Val(child.get(), "anchor");
      if (id.empty()) SetWordLink(block, linked, anchor);
      else if (auto rel = model.links.find(id); rel != model.links.end() && rel->second.external) {
        const auto type = std::string_view(rel->second.type);
        auto slash = type.rfind('/');
        if (slash != type.npos && type.substr(slash + 1) == "hyperlink" && Namespace(type.substr(0, slash)) == Ns::kOfficeRel)
          SetExternalLink(block, linked, rel->second.target, anchor);
      }
      ReadInline(model, child.get(), styles, linked, block, binding, fields, objects);
    } else if (tag == "smartTag" || tag == "customXml" ||
               tag == "ins" || tag == "moveTo" || tag == "sdt" || tag == "sdtContent" || tag == "fldSimple") {
      if ((tag == "fldSimple" && !model.page_story) || tag == "sdt" || tag == "ins" || tag == "moveTo") block.editable = false;
      if (tag == "fldSimple") {
        if (!fields.empty()) ReadFieldButton(fields.back(), fields.size() > 1);
        auto lock = Val(child.get(), "fldLock");
        auto dirty = Val(child.get(), "dirty");
        fields.push_back({Val(child.get(), "instr"), true, false, !lock.empty() && On(lock), !dirty.empty() && On(dirty), child.get()});
        ReadFieldButton(fields.back(), fields.size() > 1);
        if (fields.back().suppress_button) { fields.pop_back(); continue; }
        ReadCaptionField(styles, fields.back());
        EmitCheckbox(model, fields.back(), block, inherited);
        if (fields.back().form_result_id != SIZE_MAX) model.form_bindings[fields.back().form_result_id].end = child.get();
      }
      ReadInline(model, child.get(), styles, inherited, block, binding, fields, objects);
      if (tag == "fldSimple" && !fields.empty()) {
        FinishFieldButton(fields.back(), block, binding, inherited);
        AddMissingCaptionResult(model, fields.back(), child.get(), block, binding, inherited);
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
      CollectWordObjects(child.get(), objects);
    } else if (tag == "fldChar") {
      if (!model.page_story) block.editable = false;
      const auto type = Val(child.get(), "fldCharType");
      if (!fields.empty()) ReadFieldButton(fields.back(), fields.size() > 1);
      if (type == "begin") {
        auto lock = Val(child.get(), "fldLock");
        auto dirty = Val(child.get(), "dirty");
        auto& field = fields.emplace_back();
        field.start = child.get();
        field.locked = !lock.empty() && On(lock);
        field.dirty = !dirty.empty() && On(dirty);
      }
      else if (type == "separate" && !fields.empty()) {
        auto& field = fields.back();
        const auto words = FieldTokens(field.instruction);
        if (!field.locked && !words.empty() && base::EqualsCaseInsensitiveASCII(words[0], "TOC"))
          field.toc_separator = child.get();
        fields.back().result = true;
        ReadCaptionField(styles, fields.back());
        EmitCheckbox(model, fields.back(), block, inherited);
      } else if (type == "end" && !fields.empty()) {
        FinishFieldButton(fields.back(), block, binding, inherited);
        if (fields.back().toc_separator)
          model.contents.push_back({fields.back().toc_separator, child.get(), fields.back().instruction});
        if (!fields.back().result) ReadCaptionField(styles, fields.back());
        AddMissingCaptionResult(model, fields.back(), child.get(), block, binding, inherited);
        EmitCheckbox(model, fields.back(), block, inherited);
        if (fields.back().form_result_id != SIZE_MAX) {
          auto& form = model.form_bindings[fields.back().form_result_id];
          form.end = child.get();
          form.missing_separator = !fields.back().result;
        }
        FinishFormText(model, fields.back());
        fields.pop_back();
      }
    } else if (tag == "instrText" && !fields.empty()) {
      if (!model.page_story) block.editable = false;
      AppendFieldInstruction(fields.back(), child->Value(), inherited.hidden);
      if (fields.size() > 1 && !fields.back().result) ReadFieldButton(fields.back(), true);
    } else if (tag != "rPr" && tag != "pPr" && tag != "bookmarkEnd" &&
               tag != "commentRangeStart" && tag != "commentRangeEnd" && tag != "proofErr" &&
               tag != "lastRenderedPageBreak") {
      block.editable = false;
    }
  }
}

// VML child rectangles are expressed in their containing group's coordinate
// system. Physical units occur on the outer group, not on its children.
std::map<std::string, std::string> ShapeStyle(Node* shape) {
  std::map<std::string, std::string> result;
  auto style = Attr(shape, "style");
  for (auto item : base::SplitStringPiece(style, ";", base::TRIM_WHITESPACE, base::SPLIT_WANT_NONEMPTY)) {
    size_t colon = item.find(':');
    if (colon != item.npos) result.emplace(item.substr(0, colon), item.substr(colon + 1));
  }
  return result;
}

double ShapeUnit(std::string_view value, double fallback = 0) {
  double scale = 1;
  if (value.ends_with("pt")) { scale = 96.0 / 72; value.remove_suffix(2); }
  else if (value.ends_with("in")) { scale = 96; value.remove_suffix(2); }
  else if (value.ends_with("px")) value.remove_suffix(2);
  double n;
  return base::StringToDouble(value, &n) && std::isfinite(n) ? std::clamp(n * scale, -1e7, 1e7) : fallback;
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
  if (!transform || (!transform->Attr("rot").empty() && transform->Attr("rot") != "0")) return false;
  if (group) {
    if (!First(transform, A, "chExt") ||
        (!transform->Attr("flipH").empty() && On(transform->Attr("flipH"))) ||
        (!transform->Attr("flipV").empty() && On(transform->Attr("flipV")))) return false;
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
  if (First(adj, A, "gd") || First(props, A, "gradFill") || First(props, A, "blipFill") ||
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
  for (size_t i = chain.size() - 1; i > 0; --i) {
    auto* group = First(ShapeProperties(chain[i]), A, "xfrm");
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
  if (!std::isfinite(x + y + w + h) || w < 0 || h < 0) return {};
  bottom = Attr(DrawingChild(shape, "bodyPr", kWps), "anchor") == "b";
  return {base::ClampRound(std::clamp(x, -32768., 32768.)), base::ClampRound(std::clamp(y, -32768., 32768.)),
          base::ClampRound(std::clamp(w, 0., 32768.)), base::ClampRound(std::clamp(h, 0., 32768.))};
}

std::optional<uint32_t> ShapePaint(Node* props, Node* ref, const WordTheme& theme) {
  if (First(props, A, "noFill")) return {};
  auto* source = First(props, A, "solidFill");
  if (!source && Attr(ref, "idx") != "0") source = ref;
  auto* color = First(source, A, "srgbClr");
  auto rgb = ReadRgb(Attr(color, "val"));
  if (!rgb && (color = First(source, A, "sysClr"))) rgb = ReadRgb(color->Attr("lastClr"));
  if (!rgb) {
    color = First(source, A, "schemeClr");
    auto key = Attr(color, "val");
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
  }
  return ApplyDrawingColorTransforms(color, SK_ColorBLACK | *rgb);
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
  auto* transform = First(props, A, "xfrm");
  const bool flip_x = !Attr(transform, "flipH").empty() && On(Attr(transform, "flipH"));
  const bool flip_y = !Attr(transform, "flipV").empty() && On(Attr(transform, "flipV"));
  SkPathBuilder path;
  auto vertex = [&](double x, double y) {
    SkPoint point{float(bounds.x() + (flip_x ? 1 - x : x) * bounds.width()),
                  float(bounds.y() + (flip_y ? 1 - y : y) * bounds.height())};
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
      double vx = flip_x ? -bounds.width() : bounds.width(), vy = flip_y ? -bounds.height() : bounds.height();
      double norm = std::hypot(vx, vy);
      if (!norm) return;
      double x = tail != flip_x ? bounds.right() : bounds.x(), y = tail != flip_y ? bounds.bottom() : bounds.y();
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
      for (int i = 0; i < 10; ++i) {
        double angle = (i / 5. - .5) * std::numbers::pi;
        double radius = i % 2 ? .382 : 1.;
        vertex(.5 + radius * std::cos(angle) * .525731, (.5 + radius * std::sin(angle) * .5) / .904508);
      }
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

// VML polygon coordinates may omit zeros, e.g. "m,l,100,200,100xe".
// Ignore a path as a whole if it uses commands requiring another geometry type.
std::optional<WordPolygon> ReadPolygon(Node* shape, const WordSection& doc) {
  auto color = Attr(shape, "fillcolor");
  if (color.size() < 7 || color.front() != '#' || Attr(shape, "filled") == "f") return {};
  auto rgb = ReadRgb(color.substr(1, 6));
  if (!rgb) return {};
  bool bottom = false;
  WordShapeAnchor anchor;
  const auto rect = ShapeBounds(shape, doc, bottom, anchor);
  auto [width, height] = VmlPair(Attr(shape, "coordsize"), 21600);
  auto [ox, oy] = VmlPair(Attr(shape, "coordorigin"), 0);
  if (rect.IsEmpty() || width <= 0 || height <= 0) return {};

  auto* fill = DrawingChild(shape, "fill", shape->uri);
  std::string opacity = Attr(fill, "opacity");
  bool fixed = opacity.ends_with('f');
  if (fixed) opacity.pop_back();
  double alpha = ShapeUnit(opacity, fixed ? 65536 : 1) / (fixed ? 65536 : 1);
  WordPolygon polygon{{}, (uint32_t(std::lround(std::clamp(alpha, 0.0, 1.0) * 255)) << 24) | *rgb, anchor};
  auto path = Attr(shape, "path");
  if (path.empty() || path.size() > 65536) return {};
  size_t pos = 0;
  double x = 0, y = 0;
  bool closed = false;
  while (pos < path.size()) {
    const char command = path[pos++];
    if (command == ' ') continue;
    if (command == 'x') { closed = true; continue; }
    if (command == 'e') break;
    if (closed || (command != 'm' && command != 'l' && command != 'r') ||
        (command == 'm') != polygon.points.empty()) return {};
    size_t end = pos;
    while (end < path.size() && !base::IsAsciiAlpha(path[end])) ++end;
    auto args = base::SplitStringPiece(std::string_view(path).substr(pos, end - pos), ",",
                                       base::TRIM_WHITESPACE, base::SPLIT_WANT_ALL);
    if (args.empty() || args.size() % 2) return {};
    for (size_t j = 0; j < args.size(); j += 2) {
      double px = 0, py = 0;
      if ((!args[j].empty() && !base::StringToDouble(args[j], &px)) ||
          (!args[j + 1].empty() && !base::StringToDouble(args[j + 1], &py))) return {};
      x = command == 'r' ? x + px : px;
      y = command == 'r' ? y + py : py;
      const double page_x = rect.x() + (x - ox) * rect.width() / width;
      const double page_y = rect.y() + (y - oy) * rect.height() / height;
      if (!std::isfinite(page_x + page_y) || std::abs(page_x) > 1e6 || std::abs(page_y) > 1e6) return {};
      polygon.points.emplace_back(page_x, page_y);
    }
    pos = end;
  }
  if (!closed || polygon.points.size() < 3) return {};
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

struct TableContext {
  explicit TableContext(Node* table, const Styles& styles) {
    auto* properties = table->First(W, "tblPr");
    sources.push_back(properties);
    auto id = Val(First(properties, W, "tblStyle"));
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
    if (auto* grid = table->First(W, "tblGrid")) logical_columns = grid->All(W, "gridCol").size();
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
        for (auto* cell : child->All(W, "tc"))
          width = std::min(1000000, width + Units(Val(First(cell->First(W, "tcPr"), W, "gridSpan")), 1, 1, 1, 65535));
        logical_columns = std::max(logical_columns, width + Units(Val(First(props, W, "gridAfter")), 1, 0, 0, 65535));
      } else if (IsAlternate(*child)) {
        if (auto* branch = SelectBranch(*child)) IndexRows(branch);
      } else if (child->Is(W, "sdt") || child->Is(W, "sdtContent") || child->Is(W, "customXml") ||
                 child->Is(W, "ins") || child->Is(W, "moveTo")) IndexRows(child.get());
    }
  }

  void SelectStyles(Node* row, Node* row_flags, Node* cell_flags, int column, int span) {
    if (cell_styles.empty()) return;
    Node* look = Property("tblLook");
    unsigned mask = 0;
    base::HexStringToUInt(Val(look), &mask);
    auto enabled = [&](std::string_view name, unsigned bit) {
      auto value = Val(look, name);
      return value.empty() ? (mask & bit) != 0 : On(value);
    };
    auto flag = [](Node* flags, std::string_view name, size_t index, bool fallback) {
      auto value = Val(flags, name);
      if (!value.empty()) return On(value);
      auto bits = Val(flags);
      return bits.size() == 12 ? bits[index] == '1' : fallback;
    };
    const bool is_cell = column >= 0;
    bool use_first_row = enabled("firstRow", 0x20), use_first_col = enabled("firstColumn", 0x80);
    bool top = (use_first_row || !look) && flag(row_flags, "firstRow", 0, use_first_row && row_index == 0);
    bool bottom = (enabled("lastRow", 0x40) || !look) &&
        flag(row_flags, "lastRow", 1, enabled("lastRow", 0x40) && row == last_row);
    bool left = is_cell && (use_first_col || !look) && flag(cell_flags, "firstColumn", 2, use_first_col && column == 0);
    bool right = is_cell && (enabled("lastColumn", 0x100) || !look) &&
        flag(cell_flags, "lastColumn", 3, enabled("lastColumn", 0x100) && column + span == logical_columns);
    std::vector<Node*> selected(cell_styles.rbegin(), cell_styles.rend());
    auto apply = [&](std::string_view region) {
      auto it = regions.find(region);
      if (it != regions.end()) selected.insert(selected.end(), it->second.begin(), it->second.end());
    };
    apply("wholeTable");
    if (!top && !bottom && !enabled("noHBand", 0x200)) {
      int size = Units(Val(Property("tblStyleRowBandSize")), 1, 1, 1, 65535);
      bool odd = std::max(0, row_index - int(use_first_row)) / size % 2 == 0;
      if (flag(row_flags, "oddHBand", 6, odd)) apply("band1Horz");
      if (flag(row_flags, "evenHBand", 7, !odd)) apply("band2Horz");
    }
    if (is_cell && !left && !right && !enabled("noVBand", 0x400)) {
      int size = Units(Val(Property("tblStyleColBandSize")), 1, 1, 1, 65535);
      bool odd = std::max(0, column - int(use_first_col)) / size % 2 == 0;
      if (flag(cell_flags, "oddVBand", 4, odd)) apply("band1Vert");
      if (flag(cell_flags, "evenVBand", 5, !odd)) apply("band2Vert");
    }
    if (left) apply("firstCol");
    if (right) apply("lastCol");
    if (top) apply("firstRow");
    if (bottom) apply("lastRow");
    if (top && left) apply("nwCell");
    if (top && right) apply("neCell");
    if (bottom && left) apply("swCell");
    if (bottom && right) apply("seCell");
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
  std::vector<CellWidth> cell_widths;
  bool fixed = false;

  void RequestWidth(int column, int span, Node* width) {
    if (!fixed || !span || !width) return;
    auto type = Val(width, "type");
    const bool percent = type == "pct";
    if (!percent && !type.empty() && type != "dxa") return;
    int value = percent ? TablePercent(width) : TwipUnits(Val(width, "w"), 1, 0, 0, 491520);
    if (value) cell_widths.push_back({row_index, column, span, value, percent});
  }

  void ApplyFixedWidths(int columns, int available, std::vector<int>& edges) const {
    if (cell_widths.empty() || columns <= 0 || columns > 65535) return;
    auto* table = Property("tblW");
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

  std::vector<Node*> sources;
  std::map<int, Node*> row_exceptions;
  std::vector<Node*> cell_styles;
  std::vector<Node*> row_styles;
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

bool Body(Model& model, Node* node, Styles& styles, int& next_row, int row, int col,
          bool editable, std::vector<WordField>& fields, std::optional<WordShading> cell_fill = std::nullopt,
          TableContext* table = nullptr, std::optional<size_t>* pending_mark = nullptr,
          const base::FunctionRef<bool()>* finish_section = nullptr) {
  std::optional<size_t> local_mark;
  auto& deleted_mark = pending_mark ? *pending_mark : local_mark;
  for (const auto& child : node->children) {
    if (IsAlternate(*child)) {
      if (auto* branch = SelectBranch(*child); branch && !Body(model, branch, styles, next_row, row, col, false, fields, cell_fill, table, &deleted_mark, finish_section))
        return false;
      continue;
    }
    if (Namespace(child->uri) != W) continue;
    auto tag = child->Local();
    if (tag == "moveFrom" || tag == "moveTo") model.doc->reliable_page_fields = false;
    if (tag == "tbl" || tag == "tr" || tag == "sectPr" || tag == "altChunk") deleted_mark.reset();
    if (MoveBoundary(model, child.get())) continue;
    const Bookmark start = deleted_mark ? Bookmark{*deleted_mark, model.doc->blocks[*deleted_mark].runs.size()} :
                                          Bookmark{model.doc->blocks.size(), 0};
    if (tag == "bookmarkStart" || tag == "bookmarkEnd" || tag == "commentRangeStart" || tag == "commentRangeEnd") {
      ReadRangeBoundary(model, child.get(), start);
    } else if (tag == "p") {
      auto* props = child->First(W, "pPr");
      const auto style_id = Val(First(props, W, "pStyle"));
      auto [block, base] = table && !table->row_styles.empty() ?
          styles.Paragraph(style_id, table->row_styles, &table->paragraphs) : styles.Paragraph(style_id);
      block.word_grid = model.doc->word_sections.at(model.word_section).GridFor(table != nullptr);
      block.body_paragraph = node->Is(W, "body");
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
      auto* control = node->Is(W, "sdtContent") ? node->parent.get() : nullptr;
      if (!control || !control->Is(W, "sdt") || !fields.empty() ||
          !ReadContentCheckbox(model, control, block, base, styles, child.get()))
        ReadInline(model, child.get(), styles, base, block, binding, fields, objects);
      for (auto* shape : objects.shapes) {
        if (auto polygon = shape->uri == kWps ? NativeShape(shape, styles.theme) : ReadPolygon(shape, model.doc->word_sections[model.word_section])) block.polygons.push_back(std::move(*polygon));
      }
      if (First(mark_props, W, "moveFrom") && block.runs.empty() && row < 0 &&
          !block.ends_section && objects.shapes.empty() && !objects.has_drawing && objects.boxes.empty()) continue;
      if (block.runs.empty()) {
        block.runs.push_back(block.mark);
        if (block.mark.hidden) block.editable = false;
      }
      if (objects.story_drawing) {
        block.replaceable_story_drawing = block.editable && !model.package->signed_package;
        block.editable = false;
      }
      if (!model.Add(std::move(block), std::move(binding))) return false;
      const size_t anchor = start.block;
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
        auto outer_moves = std::exchange(model.move_ranges, {});
        if (!Body(model, box, styles, next_row, row, col, false, box_fields)) return false;
        model.move_ranges = std::move(outer_moves);
        bool bottom = false;
        WordShapeAnchor placement;
        auto bounds = ShapeBounds(box->parent->parent, model.doc->word_sections[model.word_section], bottom, placement);
        if (!bounds.IsEmpty()) {
          // VML textbox insets are physical lengths in left, top, right, bottom order.
          Node* shape = box->parent->parent;
          auto* body_props = DrawingChild(shape, "bodyPr", kWps);
          if (body_props) {
            auto name = Attr(First(ShapeProperties(shape), A, "prstGeom"), "prst");
            if (name == "ellipse") bounds.Inset(gfx::Insets::VH(base::ClampRound(.146447 * bounds.height()), base::ClampRound(.146447 * bounds.width())));
            if (name == "triangle") bounds.Inset(gfx::Insets::TLBR(bounds.height() / 2, bounds.width() / 4, 0, bounds.width() / 4));
          }
          const auto inset = Attr(box->parent, "inset");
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
      const int table_id = next_row;
      const size_t first = model.doc->blocks.size();
      TableContext context(child.get(), styles);
      const int available = model.doc->word_sections[model.word_section].ColumnBounds(0).width() * 15;
      if (!Body(model, child.get(), styles, next_row, row, col, editable, fields, cell_fill, &context, nullptr, finish_section)) return false;
      // Apply this grid only to its own rows; nested tables have their own grid.
      auto* grid = child->First(W, "tblGrid");
      std::vector<int> edges{0};
      if (grid) {
        for (auto* column : grid->All(W, "gridCol"))
          edges.push_back(base::saturated_cast<int>(int64_t{edges.back()} + TwipUnits(Val(column, "w"), 1, 0, 0, 65535)));
      }
      auto* preferred = context.Property("tblW");
      auto* indent = context.Property("tblInd");
      auto* bidi = context.Property("bidiVisual");
      const bool rtl = bidi && On(Val(bidi));
      const int spacing = TwipUnits(Val(context.Property("tblCellSpacing"), "w"), 15, 0, 0, 32000);
      int first_row = INT_MAX, last_row = -1, columns = std::max(context.logical_columns, static_cast<int>(edges.size()) - 1);
      for (size_t i = first; i < model.doc->blocks.size(); ++i) {
        const auto& cell = model.doc->blocks[i];
        if (cell.table_depth_set || cell.column < 0) continue;
        first_row = std::min(first_row, cell.row);
        last_row = std::max(last_row, cell.row);
        columns = std::max(columns, cell.column + cell.grid_span);
      }
      context.ApplyFixedWidths(columns, available, edges);
      for (size_t i = first; i < model.doc->blocks.size(); ++i) {
        auto& b = model.doc->blocks[i];
        if (b.table_depth_set || b.column < 0) continue;
        b.table_depth_set = true;
        b.table_id = table_id;
        b.rtl_table = rtl;
        b.table_columns = columns;
        b.fixed_table_layout = context.fixed;
        Node* exception = nullptr;
        if (auto it = context.row_exceptions.find(b.row); it != context.row_exceptions.end()) exception = it->second;
        b.cell_spacing = TwipUnits(Val(First(exception, W, "tblCellSpacing"), "w"), 15, spacing, 0, 32000);
        CellEdges perimeter;
        std::array<std::string_view, 4> sides{b.column ? "insideV" : "left",
            b.column + b.grid_span < columns ? "insideV" : "right", b.row == first_row ? "top" : "insideH",
            std::max(b.row, b.merge_end_row) == last_row ? "bottom" : "insideH"};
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
        if (Val(indent, "type") == "dxa") b.table_indent = TwipUnits(Val(indent, "w"), 15, 0, -32768, 32768);
        if (Val(preferred, "type") == "dxa") b.table_width = TwipUnits(Val(preferred, "w"), 15, 0, 0, 32768);
        if (Val(preferred, "type") == "pct") b.table_percent = TablePercent(preferred);
        if (static_cast<size_t>(b.column + b.grid_span) >= edges.size()) continue;
        b.grid_start = edges[b.column];
        b.grid_end = edges[b.column + b.grid_span];
        b.grid_total = edges.back();
      }
    } else if (tag == "tr") {
      auto* row_props = child->First(W, "trPr");
      if (First(row_props, W, "del")) continue;
      const int r = next_row++;
      if (auto* exception = child->First(W, "tblPrEx"); table && exception) table->row_exceptions.emplace(r, exception);
      int c = Units(Val(First(row_props, W, "gridBefore")), 1, 0, 0, 65535);
      auto* row_flags = First(row_props, W, "cnfStyle");
      if (table) {
        table->SelectStyles(child.get(), row_flags, nullptr, -1, 0);
        table->RequestWidth(0, c, table->RowProperty(row_props, "wBefore"));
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
      const auto cells = child->All(W, "tc");
      for (size_t begin = 0, end; begin < cells.size(); begin = end) {
        auto* props = cells[begin]->First(W, "tcPr");
        end = begin + 1;
        if (Val(First(props, W, "hMerge")) == "restart") {
          while (end < cells.size()) {
            auto* merge = First(cells[end]->First(W, "tcPr"), W, "hMerge");
            if (!merge || (!Val(merge).empty() && Val(merge) != "continue")) break;
            ++end;
          }
        }
        int span = 0;
        for (size_t n = begin; n < end; ++n) {
          auto* member = cells[n]->First(W, "tcPr");
          const int columns = Units(Val(First(member, W, "gridSpan")), 1, 1, 1, 65535);
          if (table && table->fixed) {
            table->SelectStyles(child.get(), row_flags, First(member, W, "cnfStyle"), c + span, columns);
            auto* width = First(member, W, "tcW");
            table->RequestWidth(c + span, columns, width ? width : table->CellProperty("tcW"));
          }
          span = std::min(1000000, span + columns);
        }
        if (table && (!table->fixed || end != begin + 1))
          table->SelectStyles(child.get(), row_flags, First(props, W, "cnfStyle"), c, span);
        auto cell_property = [&](std::string_view name) {
          auto* direct = First(props, W, name);
          return direct || !table ? direct : table->CellProperty(name);
        };
        auto* hide = cell_property("hideMark");
        auto* nowrap = cell_property("noWrap");
        auto* preferred_cell = cell_property("tcW");
        std::optional<int> nowrap_width;
        auto* row_layout = First(child->First(W, "tblPrEx"), W, "tblLayout");
        const bool fixed_row = row_layout ? Val(row_layout, "type") == "fixed" : table && table->fixed;
        if (!fixed_row && nowrap && On(Val(nowrap))) {
          const auto type = Val(preferred_cell, "type");
          if (!preferred_cell || type == "auto" || type == "pct") nowrap_width = 0;
          else if (type.empty() || type == "dxa") {
            const int preferred = TwipUnits(Val(preferred_cell, "w"), 15, 0, 0, 32768);
            if (preferred) nowrap_width = preferred;
          }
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
          if (!Body(model, cells[n], styles, next_row, r, c, editable && !First(row_props, W, "ins"),
                    fields, fill, table, nullptr, finish_section)) return false;
        }
        std::optional<size_t> anchor;
        const auto key = std::pair(c, span);
        if (table && merge && first < model.doc->blocks.size() && model.doc->blocks[first].row == r) {
          auto previous = table->merges.find(key);
          if (Val(merge) == "restart") next_merges.emplace(key, first);
          else if ((Val(merge).empty() || Val(merge) == "continue") && previous != table->merges.end()) {
            anchor = model.doc->blocks[previous->second].source_index;
            auto& origin = model.doc->blocks[previous->second];
            origin.merge_end_row = r;
            if (borders[3].eighth_points) origin.cell_edges[3] = borders[3];
            origin.merge_ends_exact = exact > 0;
            next_merges.emplace(key, previous->second);
          }
        }
        for (size_t i = first; i < model.doc->blocks.size(); ++i) {
          auto& b = model.doc->blocks[i];
          if (b.row != r) continue;
          b.grid_span = span;
          b.row_min_height = minimum;
          b.row_exact_height = exact;
          b.cell_margins = insets;
          b.nowrap_width = nowrap_width;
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
        table->RequestWidth(c, after, width_after);
        ++table->row_index;
        table->merges = std::move(next_merges);
        table->logical_columns = std::max(table->logical_columns, c + after);
      }
    } else if (tag == "sdt" || tag == "sdtContent" || tag == "customXml" || tag == "ins" || tag == "moveTo") {
      if (!Body(model, child.get(), styles, next_row, row, col, editable && tag != "sdt" && tag != "ins" && tag != "moveTo", fields, cell_fill, table, &deleted_mark, finish_section))
        return false;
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
    } else if (IsAlternate(*child)) {
      if (auto* branch = SelectBranch(*child)) CollectSections(branch, properties, ends);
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

std::string EnsureWordRelationship(Model& model, Node* owner, const std::string& role, const std::string& part) {
  std::string id;
  for (const auto& [key, rel] : model.links)
    if (rel.Is(role) && rel.target == part) { id = key; break; }
  const std::string ns = owner->uri == "http://purl.oclc.org/ooxml/wordprocessingml/main" ?
      "http://purl.oclc.org/ooxml/officeDocument/relationships" :
      "http://schemas.openxmlformats.org/officeDocument/2006/relationships";
  if (id.empty()) {
    auto path = StoryRelsPath(model.package->main);
    auto actual = model.package->FindPart(path);
    if (!actual.empty()) path = actual;
    else if (!model.package->AddPart(path,
        "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\"/>",
        "application/vnd.openxmlformats-package.relationships+xml")) return {};
    auto* root = model.package->Part(path);
    if (!root) return {};
    size_t number = model.links.size();
    do { id = "rIdCrOffice" + base::NumberToString(++number); } while (model.links.contains(id));
    auto* rel = root->Add("Relationship");
    rel->SetAttr("Id", id);
    rel->SetAttr("Type", ns + "/" + role);
    rel->SetAttr("Target", "/" + part);
    model.links.emplace(id, Relationship{ns + "/" + role, part, false});
    model.modified.insert(path);
  }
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

void WriteParagraphProperties(Node* paragraph, const WordParagraphEdit& edit, Model* model = nullptr,
                              const std::string* style = nullptr) {
  const auto& [alignment, patch, bidi] = edit;
  if (alignment.empty() && patch.empty() && !style) return;
  auto* props = paragraph->First(W, "pPr");
  if (!props) props = paragraph->Add("pPr", paragraph->children.empty() ? nullptr : paragraph->children.front().get());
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
  if (run.snap_to_grid != inherited.snap_to_grid)
    SetWordValue(Property(formatting, "snapToGrid", " vanish webHidden color spacing w kern position sz szCs highlight u effect bdr shd fitText vertAlign rtl cs em lang eastAsianLayout specVanish oMath rPrChange "), run.snap_to_grid ? "1" : "0");
  if (run.underline != inherited.underline) {
    SetWordValue(Property(formatting, "u", " effect bdr shd fitText vertAlign rtl cs em lang eastAsianLayout specVanish oMath rPrChange "), std::string(Run::UnderlineName(run.underline)));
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
  if (run.rgb && run.rgb != inherited.rgb) {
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
    if (!run.field_code.empty()) field_char("end");
  }
  return true;
}

bool ChangedFormatting(const Run& run, const Run& original) {
  return run.all_caps != original.all_caps || run.small_caps != original.small_caps || run.tracking != original.tracking || run.word_position != original.word_position || run.double_strike != original.double_strike || run.snap_to_grid != original.snap_to_grid || run.underline != original.underline || run.strike != original.strike || run.highlight != original.highlight || run.baseline != original.baseline || run.rgb != original.rgb || run.bold != original.bold || run.italic != original.italic || run.complex_bold != original.complex_bold ||
         run.complex_italic != original.complex_italic || FontChanged(run, original) ||
         run.half_points != original.half_points || run.complex_half_points != original.complex_half_points;
}

void CollectIds(Node* node, std::set<int>& ids) {
  int id;
  if (base::StringToInt(Val(node, "id"), &id) && id >= 0) ids.insert(id);
  for (const auto& child : node->children) CollectIds(child.get(), ids);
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

void WriteTrackedLeaf(Model& model, Node* paragraph, Node* leaf, const Run& original, base::span<const Run> runs,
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
      local += stop - offset;
      offset = stop;
    }
  }
  deletion();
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
      width_property(tc->Add("tcPr")->Add("tcW"), "dxa", column_width(column));
    }
    if (!tc) return false;
    Node* p = tc->Add("p");
    if (!block.style.empty()) SetWordValue(p->Add("pPr")->Add("pStyle"), block.style);
    WriteParagraphProperties(p, {block.alignment, block.paragraph_patch, block.bidi});
    for (const Run& run : block.runs) {
      if (run.text.empty()) continue;
      std::string utf8;
      if (!base::UTF16ToUTF8(run.text.data(), run.text.size(), &utf8) ||
          std::ranges::any_of(run.text, [](char16_t c) {
            return (c < 32 && c != 9 && c != 10 && c != 13) || c == 0xfffe || c == 0xffff;
          })) return false;
      auto* r = p->Add("r");
      WriteRunFormatting(r->Add("rPr"), run, block.mark);
      WriteText(r, nullptr, run.text);
    }
  }
  return column == columns - 1;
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

// Rewrite only a heading-based TOC result, keeping both boundary runs, the
// containing content control and everything outside the outer field.
bool UpdateContentsField(Model& model, const Model::ContentsField& field, const TocUpdate& update,
                         std::set<int>& ids, int& next_id) {
  Node* begin_run = field.separate->parent, *end_run = field.end->parent;
  if (!begin_run || !end_run || begin_run == end_run || !begin_run->Is(W, "r") || !end_run->Is(W, "r")) return false;
  Node* first = begin_run->parent, *last = end_run->parent;
  if (!first || !last || !first->Is(W, "p") || !last->Is(W, "p") || first->parent != last->parent) return false;
  Node* container = first->parent;
  if (!container || !(container->Is(W, "body") || container->Is(W, "sdtContent"))) return false;
  std::map<Node*, size_t> positions;
  for (size_t n = 0; n < model.bindings.size(); ++n) positions.emplace(model.bindings[n].container.get(), n);
  if (!positions.contains(first) || !positions.contains(last)) return false;
  size_t start = positions[first], finish = positions[last];
  if (start > finish || finish >= update.pages.size()) return false;
  if (!update.entire) {
    for (size_t n = start; n <= finish; ++n) {
      const auto& block = model.doc->blocks[n];
      for (size_t r = 0; r < block.runs.size(); ++r) {
        const auto& run = block.runs[r];
        if (!run.toc_page || r >= model.bindings[n].leaves.size()) continue;
        auto label = update.bookmark_pages.find({run.field_target, run.field_number});
        if (label == update.bookmark_pages.end()) continue;
        auto* leaf = model.bindings[n].leaves[r];
        auto page = run.field_code == "continuation" ? "" : base::UTF16ToUTF8(label->second);
        if (leaf->Is(W, "t") && leaf->Value() != page) {
          leaf->SetText(std::move(page), true);
          model.modified.insert(model.package->main);
        }
      }
    }
    return true;
  }
  int low = 1, high = 3;
  bool links = false, outline = false;
  const auto tokens = FieldTokens(field.instruction);
  for (size_t j = 1; j < tokens.size(); ++j) {
    auto key = base::ToLowerASCII(tokens[j]);
    if (key == "\\h") links = true;
    else if (key == "\\u") outline = true;
    else if (key == "\\z") continue;
    else if (key == "\\o" && ++j < tokens.size()) {
      auto range = base::SplitStringPiece(tokens[j], "-", base::TRIM_WHITESPACE, base::SPLIT_WANT_ALL);
      if (range.size() != 2 || !base::StringToInt(range[0], &low) || !base::StringToInt(range[1], &high) ||
          low < 1 || high > 9 || low > high) return false;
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
  struct Heading { int level; std::string title, bookmark, page; };
  std::vector<Heading> headings;
  for (size_t n = 0; n < model.doc->blocks.size(); ++n) {
    const auto& block = model.doc->blocks[n];
    if ((n >= start && n <= finish) || block.floating_text || block.endnote_paragraph) continue;
    const int level = block.outline + 1;
    if (level < low || level > high || (!outline && !block.heading_style) || block.Text().empty()) continue;
    Node* p = model.bindings[n].container;
    if (!p || !p->Is(W, "p")) continue;
    bool in_textbox = false;
    for (Node* parent = p->parent; parent; parent = parent->parent)
      if (parent->Is(W, "txbxContent")) { in_textbox = true; break; }
    if (in_textbox) continue;
    std::string name;
    for (auto* mark : p->All(W, "bookmarkStart")) {
      auto candidate = Val(mark, "name");
      auto found = model.doc->bookmarks.find(candidate);
      if (candidate.starts_with("_Toc") && (found == model.doc->bookmarks.end() || found->second.block == n)) {
        name = candidate;
        break;
      }
    }
    if (name.empty()) {
      do {
        if (next_id == INT_MAX) return false;
        ++next_id;
        name = "_TocCrOffice" + base::NumberToString(next_id);
      } while (ids.contains(next_id) || model.doc->bookmarks.contains(name));
      ids.insert(next_id);
      auto* props = p->First(W, "pPr");
      auto* mark = p->Add("bookmarkStart", props ? props->Next() : p->children.empty() ? nullptr : p->children.front().get());
      SetWordAttribute(mark, "name", name);
      SetWordAttribute(mark, "id", base::NumberToString(next_id));
      SetWordAttribute(p->Add("bookmarkEnd"), "id", base::NumberToString(next_id));
    }
    const auto label = block.list_marker.text.empty() ? block.Text() : block.list_marker.text + u" " + block.Text();
    headings.push_back({level, base::UTF16ToUTF8(label), name, base::UTF16ToUTF8(update.pages[n])});
  }
  // Keep the source paragraph and tab formatting for each TOC level.
  std::map<int, std::unique_ptr<Node>> formats;
  for (size_t n = start; n <= finish; ++n) {
    auto* props = model.bindings[n].container->First(W, "pPr");
    const auto style = base::ToLowerASCII(Val(First(props, W, "pStyle")));
    if (style.size() == 4 && style.starts_with("toc") && style[3] >= '1' && style[3] <= '9')
      formats.try_emplace(style[3] - '0', props->Clone());
  }
  // Detach the old cache while bindings still own raw pointers into it.
  // The caller retains removed nodes until Model and its bindings go away.
  auto remove = [&](Node* node) { model.removed_toc_nodes.push_back(node->parent->Take(node)); };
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
    auto fmt = formats.find(entry.level);
    if (auto* old = output->First(W, "pPr")) remove(old);
    Node* before = output->children.empty() ? nullptr : output->children.front().get();
    auto* props = fmt == formats.end() ? output->Add("pPr", before) : output->Insert(fmt->second->Clone(), before);
    auto* style = props->First(W, "pStyle");
    if (!style) style = props->Add("pStyle", props->children.empty() ? nullptr : props->children.front().get());
    SetWordValue(style, "TOC" + base::NumberToString(entry.level));
    Node* boundary = first == last && !j ? end_run : nullptr;
    auto* label = links ? output->Add("hyperlink", boundary) : output;
    if (links) SetWordAttribute(label, "anchor", entry.bookmark);
    Node* at = links ? nullptr : boundary;
    label->Add("r", at)->Add("t")->SetText(entry.title, true);
    label->Add("r", at)->Add("tab");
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

bool WriteCheckboxes(Model& model, const std::map<size_t, WordCheckboxValue>& changes) {
  for (const auto& [id, value] : changes) {
    if (id >= model.form_bindings.size() || !model.doc->checkboxes[id].Allows(value, model.doc->filling_forms)) return false;
    auto& binding = model.form_bindings[id];
    auto* data = binding.properties.get();
    const auto& choices = model.doc->checkboxes[id].choices;
    if (choices) {
      if (choices->dropdown || choices->text_input) {
        if (!binding.end) return false;
        if (choices->dropdown) {
          auto* list = data->First(W, "ddList");
          if (!list) return false;
          SetWordValue(Property(list, "result", " default listEntry "), base::NumberToString(value.selection));
        }
        const auto& text = choices->text_input ? value.text : choices->labels[value.selection];
        std::string utf8;
        if (!base::UTF16ToUTF8(text.data(), text.size(), &utf8) ||
            std::ranges::any_of(text, [](char16_t c) { return c < 32 || c == 0xfffe || c == 0xffff; })) return false;
        if (binding.text.empty()) {
          if (binding.end->Is(W, "fldSimple")) binding.text.push_back(binding.end->Add("r")->Add("t"));
          else {
            auto* run = binding.end->parent.get();
            if (!run || !run->Is(W, "r")) return false;
            if (binding.missing_separator) SetWordAttribute(run->Add("fldChar", binding.end), "fldCharType", "separate");
            binding.text.push_back(run->Add("t", binding.end));
          }
        }
        for (auto* leaf : binding.text)
          leaf->SetText(leaf == binding.text.front() ? utf8 : "", true);
      } else {
        if (binding.text.size() != 1) return false;
        auto* checked = Word14Child(data, "checked");
        if (!checked) checked = data->Add("checked", data->children.empty() ? nullptr : data->children.front().get());
        SetWordValue(checked, value.value() ? "1" : "0");
        auto* glyph = binding.text.front();
        if (glyph->Is(W, "sym")) {
          SetWordAttribute(glyph, "font", choices->fonts[value.value()]);
          SetWordAttribute(glyph, "char", base::StringPrintf("%04X", static_cast<unsigned>(choices->labels[value.value()].front())));
        } else glyph->SetText(base::UTF16ToUTF8(choices->labels[value.value()]));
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
        for (const char* attr : {"ascii", "hAnsi", "eastAsia", "cs"}) SetWordAttribute(fonts, attr, choices->fonts[value.value()]);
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

bool ReviewTextRevisions(Node* body, bool insertion, std::optional<bool> accept) {
  bool found = false;
  struct Visit { Node* node; bool restore_deleted_text; };
  std::vector<Visit> pending{{body, false}};
  std::set<Node*> joins;
  const bool keep_content = accept && *accept == insertion;
  while (!pending.empty()) {
    auto [node, restore_deleted_text] = pending.back();
    pending.pop_back();
    if (restore_deleted_text && (node->Is(W, "delText") || node->Is(W, "delInstrText")))
      node->name.replace(node->name.rfind(':') + 1, std::string::npos, node->Is(W, "delText") ? "t" : "instrText");
    if (node->Is(W, "moveFrom") || node->Is(W, "txbxContent") ||
        (Namespace(node->uri) == W && node->Local().ends_with("Change"))) continue;
    auto* parent = node->parent.get();
    if (node->Is(W, insertion ? "ins" : "del") && parent) {
      const bool mark = parent->Is(W, "rPr") && parent->parent && parent->parent->Is(W, "pPr") &&
          parent->parent->parent && parent->parent->parent->Is(W, "p");
      // The same names also mark table-row revisions and math control properties.
      const bool inline_change = parent->Is(W, "p") || parent->Is(W, "hyperlink") ||
          parent->Is(W, "ins") || parent->Is(W, "del") || parent->Is(W, "sdtContent") ||
          parent->Is(W, "smartTag") || parent->Is(W, "customXml") || parent->Is(W, "fldSimple") ||
          parent->Is(W, "moveTo") || parent->Is(W, "dir") || parent->Is(W, "bdo");
      if (mark || inline_change) {
        found = true;
        if (!accept) return true;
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
  return found;
}

bool ReviewWordFormatting(Node* body, bool paragraph, std::optional<bool> accept) {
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
    if (!previous) {
      for (const auto& child : node->children) pending.push_back(child.get());
      continue;
    }
    found = true;
    if (!accept) return true;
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

bool Model::Word(Node* root, DocumentEdits& edits) {
  auto* body = root->First(W, "body");
  if (!body) return false;
  Node* styles = nullptr;
  if (auto* link = Related(links, "styles")) {
    styles = package->Part(link->target);
    if (!styles || !styles->Is(W, "styles") || !ContentType(*package, link->target, "wordprocessingml.styles"))
      return false;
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
  bind_form_fields = (editable || doc->filling_forms) && !doc->track_revisions && !package->signed_package && !doc->opening_viewport;
  auto* protection = First(settings, W, "documentProtection");
  if (!package->signed_package && !doc->opening_viewport &&
      (!protection || !On(Val(protection, "enforcement")) || Val(protection, "enforcement").empty())) {
    doc->can_review_deletions = ReviewTextRevisions(body, false, edits.accept_deletions);
    doc->can_review_insertions = ReviewTextRevisions(body, true, edits.accept_insertions);
    doc->can_review_paragraph_formatting = ReviewWordFormatting(body, true, edits.accept_paragraph_formatting);
    doc->can_review_run_formatting = ReviewWordFormatting(body, false, edits.accept_run_formatting);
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
  for (const auto& [id, link] : links) {
    if (!link.external && link.type == "http://schemas.microsoft.com/office/2011/relationships/commentsExtended") {
      extended_comments = package->Part(link.target);
      break;
    }
  }
  ReadCommentThreads(*this, related_part("comments"), extended_comments);
  if (auto* zoom = First(settings, W, "zoom")) {
    doc->word_zoom_mode = Val(zoom);
    std::string percent = Val(zoom, "percent");
    if (percent.ends_with('%')) percent.pop_back();
    double value;
    if (base::StringToDouble(percent, &value) && std::isfinite(value) && value > 0)
      doc->word_zoom_percent = base::ClampRound(std::clamp(value, 10., 500.));
  }
  Styles formatting(styles, ReadTheme(theme, First(settings, W, "clrSchemeMapping"), language("eastAsia"), language("bidi")), related_part("numbering"), related_part("fontTable"));
  if (auto* math_defaults = First(settings, Ns::kMath, "mathPr")) {
    auto font = Attr(First(math_defaults, Ns::kMath, "mathFont"), "val", Ns::kMath);
    auto align = Attr(First(math_defaults, Ns::kMath, "defJc"), "val", Ns::kMath);
    formatting.integral_limits = Attr(First(math_defaults, Ns::kMath, "intLim"), "val", Ns::kMath);
    formatting.nary_limits = Attr(First(math_defaults, Ns::kMath, "naryLim"), "val", Ns::kMath);
    if (!font.empty()) formatting.math_family = std::move(font);
    if (!align.empty()) formatting.math_alignment = std::move(align);
  }
  if (auto* flag = First(First(settings, W, "compat"), W, "doNotUseHTMLParagraphAutoSpacing"))
    formatting.fixed_auto_spacing = On(Val(flag));
  if (!saving) {
    if (auto* table = Related(links, "fontTable")) formatting.embedded_fonts = WordFonts::Read(*package, table->target);
  }
  int compatibility = 12;
  if (auto* compat = First(settings, W, "compat")) {
    for (auto* setting : compat->All(W, "compatSetting"))
      if (setting->Attr("name", W) == "compatibilityMode" &&
          setting->Attr("uri", W) == "http://schemas.microsoft.com/office/word")
        compatibility = Units(Val(setting), 1, 12, 0, 65535);
  }
  if (compatibility < 15)
    formatting.hyphen_zone = TwipUnits(Val(First(settings, W, "hyphenationZone")), 1, 360, 0, 31680) / 15.f;
  if (auto* flag = First(settings, W, "autoHyphenation")) formatting.auto_hyphenation = On(Val(flag));
  if (auto* flag = First(settings, W, "doNotHyphenateCaps")) formatting.hyphenate_caps = !On(Val(flag));
  if (formatting.base.language.empty()) formatting.base.language = language("val");
  if (auto* flag = First(First(settings, W, "compat"), W, "balanceSingleByteDoubleByteWidth"))
    formatting.balance_space_width = On(Val(flag));
  const auto compression = Val(First(settings, W, "characterSpacingControl"));
  if (compression == "compressPunctuation") formatting.compression = ParagraphFormat::Compression::kPunctuation;
  if (compression == "compressPunctuationAndJapaneseKana") formatting.compression = ParagraphFormat::Compression::kPunctuationAndKana;
  if (auto* flag = First(First(settings, W, "compat"), W, "doNotExpandShiftReturn"))
    formatting.justify_soft_breaks = !On(Val(flag));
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
    layout.grid_in_tables = enabled(First(First(settings, W, "compat"), W, "adjustLineHeightInTable"));
    layout.keep_table_width_beside_frames = enabled(First(First(settings, W, "compat"), W, "doNotAutofitConstrainedTables"));
    if (auto* grid = First(section, W, "docGrid")) {
      auto type = Val(grid, "type");
      if (type == "lines" || type == "linesAndChars" || type == "snapToChars") {
        layout.grid.line_pitch = TwipUnits(Val(grid, "linePitch"), 1, 0, 0, 48000) / 15.f;
        if (type != "lines") {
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
    layout.vertical_alignment = Val(First(section, W, "vAlign"));
    layout.type = Val(First(section, W, "type"));
    layout.title_page = First(section, W, "titlePg") && On(Val(First(section, W, "titlePg")));
    auto* numbers = First(section, W, "pgNumType");
    layout.start = Units(Val(numbers, "start"), 1, -1, 0, INT_MAX);
    if (!Val(numbers, "fmt").empty()) layout.numbering = Val(numbers, "fmt");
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
        layout.type == "continuous" || layout.type == "nextColumn" || !Val(numbers, "chapStyle").empty() ||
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
        story.sections.emplace_back();
        story.word_sections.push_back(layout);
        Model sub(*package, story);
        if (!package->ReadLinks(path, sub.links)) return false;
        std::vector<WordField> nested;
        int story_row = 0;
        sub.page_story = true;
        if (!Body(sub, part, formatting, story_row, -1, -1, editable, nested)) return false;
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
        story.NumberParagraphs();
        doc->word_stories.emplace(path, std::move(story.blocks));
      }
    }
  }
  for (const auto& [path, changes] : edits.stories) {
    if (!modified.contains(path)) return false;
  }
  doc->paper_width = std::ranges::max_element(doc->word_sections, {}, &WordSection::paper_width)->paper_width;
  std::vector<WordField> fields;
  doc->default_word_paragraph = formatting.Paragraph("").first;
  // Emit endnote paragraphs into the read-only document flow before advancing
  // the section. Source indices, bookmarks and table anchors then keep the
  // same order on opening and when binding a save against the original XML.
  const auto* endnote_link = Related(links, "endnotes");
  std::map<int, Node*> endnotes;
  Relationships endnote_links;
  if (endnote_link) {
    auto* part = package->Part(endnote_link->target);
    if (!part || !part->Is(W, "endnotes") ||
        !ContentType(*package, endnote_link->target, "wordprocessingml.endnotes") ||
        !package->ReadLinks(endnote_link->target, endnote_links)) return false;
    for (Node* note : part->All(W, "endnote")) {
      const auto type = Val(note, "type");
      int id;
      if ((type.empty() || type == "normal") && base::StringToInt(Val(note, "id"), &id))
        endnotes.try_emplace(id, note);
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
          bindings[i].part = endnote_link->target;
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
  if (!Body(*this, body, formatting, row, -1, -1, editable || doc->filling_forms, fields, std::nullopt, nullptr, nullptr, &finish_section) ||
      !emit_endnotes()) return false;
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
        }
      }
      for (bool continuation : {false, true}) {
        if (has_separator[continuation]) continue;
        const size_t first = story.blocks.size();
        auto& paragraph = story.blocks.emplace_back();
        paragraph.starts_footnote = true;
        paragraph.runs.emplace_back();
        auto& rule = paragraph.pictures.emplace_back();
        rule.note_rule = continuation ? InlinePicture::NoteRule::kContinuation : InlinePicture::NoteRule::kSeparator;
        rule.size.set_height(6);
        doc->footnote_separators[continuation] = {first, first + 1};
      }
      story.RefreshCaptionFields();
      doc->footnote_paragraphs = std::move(story.blocks);
    }
  }
  for (const auto& [id, definition] : formatting.by_id) {
    if (id.empty() || Val(definition, "type") != "paragraph") continue;
    auto name = Val(definition->First(W, "name"));
    doc->paragraph_style_names.emplace(id, name.empty() ? id : std::move(name));
  }
  if (edits.paragraph_style) {
    const auto& [index, id] = *edits.paragraph_style;
    if (index >= bindings.size() || !doc->blocks[index].editable ||
        !doc->paragraph_style_names.contains(id)) return false;
    const auto& binding = bindings[index];
    if (!binding.container || !binding.container->Is(W, "p") || !binding.joined_paragraphs.empty()) return false;
    WriteParagraphProperties(binding.container, {}, this, &id);
    modified.insert(binding.part);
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
  if (!WriteCheckboxes(*this, edits.checkboxes)) return false;
  if (edits.forms_protection && !WriteFormsProtection(*this, root, settings, protection, *edits.forms_protection)) return false;
  doc->NumberParagraphs();
  doc->can_update_contents = editable && !package->signed_package && !doc->track_revisions && !contents.empty();
  if (edits.toc) {
    if (!doc->can_update_contents || edits.toc->pages.size() != doc->blocks.size()) return false;
    std::set<int> ids;
    if (edits.toc->entire) CollectIds(root, ids);
    int next_id = 0;
    for (const auto& field : contents)
      if (!UpdateContentsField(*this, field, *edits.toc, ids, next_id)) return false;
    if (edits.toc->entire) modified.insert(package->main);
  }
  return true;
}

bool Model::WriteWordField(Node* leaf, const Run& run, const std::u16string& value) {
  if (run.sequence_result && leaf->Is(W, "fldSimple")) leaf = leaf->Add("r")->Add("t");
  else if (run.sequence_result && leaf->Is(W, "fldChar") && Val(leaf, "fldCharType") == "end" &&
           leaf->parent && leaf->parent->Is(W, "r")) {
    auto* container = leaf->parent.get();
    if (run.missing_field_separator) SetWordAttribute(container->Add("fldChar", leaf), "fldCharType", "separate");
    leaf = container->Add("t", leaf);
  }
  if (!leaf->Is(W, "t")) return false;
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

bool Model::UpdateWord(Binding& binding, const Block& block, const BlockEdit& edit) {
  if (!binding.joined_paragraphs.empty() || edit.paragraphs.empty()) return false;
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
      styled |= runs[j].split_style.has_value() || runs[j].properties != Run::Properties::kLeaf ||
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
      WriteTrackedLeaf(*this, binding.container, leaf, original, base::span(runs).subspan(start, index - start),
                       block, style, breaks);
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
      auto* formatting = direct ? span->Insert(direct->Clone()) : span->Add("rPr");
      if (direct && runs[j].properties == Run::Properties::kMark) {
        // Paragraph-mark revision tags do not belong to a text run's rPr.
        std::erase_if(formatting->children, [](const auto& child) {
          return child->Is(W, "ins") || child->Is(W, "del") || child->Is(W, "moveFrom") ||
                 child->Is(W, "moveTo") || child->Is(W, "rPrChange");
        });
      }
      WriteRunFormatting(formatting, runs[j], *inherited);
      if (keeps_leaf(runs[j]))
        span->Insert(leaf->Clone());
      else
        WriteText(span, nullptr, runs[j].text);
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
