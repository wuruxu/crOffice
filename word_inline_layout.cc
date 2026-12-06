#include "crOffice/word_layout.h"
#include "base/i18n/break_iterator.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <tuple>

#include <hb-ot.h>
#include <pango/pangocairo.h>
#include <pango/pangofc-fontmap.h>

#include "base/strings/string_util.h"
#include "crOffice/engine/word_fonts.h"

#include "base/compiler_specific.h"
#include "base/i18n/char_iterator.h"
#include "base/numerics/clamped_math.h"
#include "base/numerics/safe_conversions.h"
#include "base/strings/utf_string_conversions.h"
#include "third_party/icu/source/common/unicode/uchar.h"
#include "third_party/icu/source/common/unicode/utf16.h"
#include "third_party/skia/include/core/SkData.h"
#include "third_party/skia/include/core/SkFont.h"
#include "third_party/skia/include/core/SkMatrix.h"
#include "third_party/skia/include/core/SkPathBuilder.h"
#include "ui/gfx/canvas.h"
#include "ui/gfx/color_utils.h"
#include "ui/gfx/image/image_skia.h"
#include "ui/gfx/platform_font.h"
#include "ui/gfx/text_utils.h"

namespace croffice {
namespace {

using FontDescription = std::unique_ptr<PangoFontDescription, decltype(&pango_font_description_free)>;

PangoFontMap* WordFontMap(const std::shared_ptr<const WordFonts>& fonts) {
  if (!fonts || fonts->families.empty()) return pango_cairo_font_map_get_default();
  if (fonts->pango) return fonts->pango.get();
  std::shared_ptr<PangoFontMap> map(pango_cairo_font_map_new_for_font_type(CAIRO_FONT_TYPE_FT), g_object_unref);
  std::unique_ptr<FcConfig, decltype(&FcConfigDestroy)> config(FcInitLoadConfigAndFonts(), FcConfigDestroy);
  if (!map || !config) return pango_cairo_font_map_get_default();
  std::map<std::string, std::set<std::string>> aliases;
  for (const auto& [name, faces] : fonts->families) {
    for (const auto& face : faces) {
      if (face.typeface) aliases[face.file.value()].insert("crOffice embedded " + name);
    }
  }
  for (const auto& [file, names] : aliases)
    FcConfigAppFontAddFile(config.get(), reinterpret_cast<const FcChar8*>(file.c_str()));
  if (auto* set = FcConfigGetFonts(config.get(), FcSetApplication)) {
    // SAFETY: Fontconfig provides nfont entries in the fonts array.
    auto patterns = UNSAFE_BUFFERS(base::span(set->fonts, static_cast<size_t>(set->nfont)));
    for (auto* pattern : patterns) {
      FcChar8* filename = nullptr;
      if (FcPatternGetString(pattern, FC_FILE, 0, &filename) != FcResultMatch) continue;
      auto file = aliases.find(reinterpret_cast<const char*>(filename));
      if (file == aliases.end()) continue;
      for (const auto& alias : file->second)
        FcPatternAddString(pattern, FC_FAMILY, reinterpret_cast<const FcChar8*>(alias.c_str()));
    }
  }
  pango_fc_font_map_set_config(PANGO_FC_FONT_MAP(map.get()), config.get());
  fonts->pango = std::move(map);
  return fonts->pango.get();
}

std::string WordPangoFamily(const Block& block, const std::string& family) {
  const auto& resolved = block.embedded_fonts ? block.embedded_fonts->ResolveFamily(family) : family;
  auto name = base::ToLowerASCII(resolved);
  if (block.embedded_fonts && block.embedded_fonts->families.contains(name))
    return "crOffice embedded " + name + "," + resolved;
  return resolved;
}

void Attribute(PangoAttrList* list, PangoAttribute* attr, size_t begin, size_t end) {
  attr->start_index = begin;
  attr->end_index = end;
  pango_attr_list_insert(list, attr);
}

using CellSpacing = gfx::RenderText::CellSpacing;

struct UnderlineSpan {
  int begin, end, pixels, rise;
  Run::LinePattern pattern;
  bool heavy;
  SkColor color;
  float extra_descent;
  bool double_line;
};

void AppendText(const Run& run, std::u16string_view text, const gfx::Font& fallback,
                std::string& bytes, PangoAttrList* attrs, const Block& block, int32_t following,
                std::map<size_t, CellSpacing>& cells, std::vector<std::pair<size_t, int32_t>>& sources,
                std::vector<UnderlineSpan>& underlines, SkColor foreground, bool custom_underlines = true) {
  bool small_cap = false, punctuation = false;
  float extra_descent = 0;
  auto append = [&](size_t begin, size_t end, const std::string& family, bool complex, bool underline) {
    const size_t first = bytes.size();
    if (!small_cap && !run.all_caps && !block.yen_for_backslash) {
      bytes += base::UTF16ToUTF8(text.substr(begin, end - begin));
    } else {
      for (int32_t pos = begin; pos < static_cast<int32_t>(end);) {
        UChar32 cp;
        U16_NEXT(text, pos, static_cast<int32_t>(end), cp);
        const auto upper = block.yen_for_backslash && cp == '\\' ? 0xa5 :
                           small_cap || run.all_caps ? u_toupper(cp) : cp;
        if (upper != cp) sources.emplace_back(bytes.size(), cp);
        char encoded[6];
        bytes.append(encoded, g_unichar_to_utf8(upper, encoded));
      }
    }
    FontDescription font(pango_font_description_new(), pango_font_description_free);
    pango_font_description_set_family(font.get(), WordPangoFamily(block, family.empty() ? fallback.GetFontName() : family).c_str());
    int pixels = run.size ? run.size : fallback.GetFontSize();
    if (complex && run.complex_half_points) pixels = std::clamp((run.complex_half_points * 2 + 1) / 3, 1, 512);
    const int half_points = complex && run.complex_half_points ? run.complex_half_points : run.half_points;
    std::string features;
    if (punctuation || (half_points ? half_points * 50 : pixels * 75) < run.kerning_threshold) features = "kern=0";
    if (run.contextual_alternates.has_value()) {
      if (!features.empty()) features += ',';
      features += *run.contextual_alternates ? "calt=1" : "calt=0";
    }
    if (run.ligatures) {
      int bit = 1;
      for (const char* tag : {"liga", "clig", "hlig", "dlig"}) {
        if (!features.empty()) features += ',';
        features += tag;
        features += (*run.ligatures & bit) ? "=1" : "=0";
        bit <<= 1;
      }
    }
    for (unsigned id = 1; run.stylistic_sets && id <= 20; ++id) {
      if (!(run.stylistic_sets & (1u << (id - 1)))) continue;
      if (!features.empty()) features += ',';
      features += "ss";
      features += char('0' + id / 10);
      features += char('0' + id % 10);
      features += "=1";
    }
    if (run.numeric_form != Run::NumericForm::kDefault) {
      if (!features.empty()) features += ',';
      features += run.numeric_form == Run::NumericForm::kOldStyle ? "onum=1,lnum=0" : "lnum=1,onum=0";
    }
    if (run.numeric_spacing != Run::NumericSpacing::kDefault) {
      if (!features.empty()) features += ',';
      features += run.numeric_spacing == Run::NumericSpacing::kTabular ? "tnum=1,pnum=0" : "pnum=1,tnum=0";
    }
    if (!features.empty()) Attribute(attrs, pango_attr_font_features_new(features.c_str()), first, bytes.size());
    if (small_cap) pixels = std::max(1, pixels - 3);
    const bool raised = run.endnote_mark || run.footnote_mark || run.baseline == Run::Baseline::kSuperscript;
    const bool lowered = !raised && run.baseline == Run::Baseline::kSubscript;
    const double rise = run.word_position * (2. / 3) + pixels * (raised ? .35 : lowered ? -.2 : 0.);
    if (rise) Attribute(attrs, pango_attr_rise_new(base::ClampRound(rise * PANGO_SCALE)), first, bytes.size());
    pango_font_description_set_absolute_size(font.get(), pixels * (raised || lowered ? .66 : 1.) * PANGO_SCALE);
    pango_font_description_set_weight(font.get(), (complex ? run.complex_bold : run.bold) ? PANGO_WEIGHT_BOLD : PANGO_WEIGHT_NORMAL);
    pango_font_description_set_style(font.get(), (complex ? run.complex_italic : run.italic) ? PANGO_STYLE_ITALIC : PANGO_STYLE_NORMAL);
    Attribute(attrs, pango_attr_font_desc_new(font.get()), first, bytes.size());
    if (underline && custom_underlines && (extra_descent || run.slide_underline != Run::LinePattern::kSolid)) {
      const auto color = run.underline_color.value_or(run.rgb ? SK_ColorBLACK | *run.rgb : foreground);
      underlines.push_back({static_cast<int>(first), static_cast<int>(bytes.size()), pixels, base::ClampRound(rise),
                            run.slide_underline, run.heavy_underline, color, extra_descent, run.underline == Run::Underline::kDouble});
    } else if (underline) {
      Attribute(attrs, pango_attr_underline_new(run.underline == Run::Underline::kDouble ?
          PANGO_UNDERLINE_DOUBLE : PANGO_UNDERLINE_SINGLE), first, bytes.size());
      if (run.underline_color) {
        const auto color = *run.underline_color;
        Attribute(attrs, pango_attr_underline_color_new(257 * SkColorGetR(color), 257 * SkColorGetG(color),
                                                        257 * SkColorGetB(color)), first, bytes.size());
      }
    }
    if (run.strike) Attribute(attrs, pango_attr_strikethrough_new(true), first, bytes.size());
    if (run.highlight || run.form_shading) {
      const auto rgb = run.highlight.value_or(Run::kFormShadeRGB);
      Attribute(attrs, pango_attr_background_new(257 * ((rgb >> 16) & 255), 257 * ((rgb >> 8) & 255),
                                                257 * (rgb & 255)), first, bytes.size());
    }
    // Pango reserves zero alpha for its default. The gradient pass paints the
    // shaped glyph outlines over this effectively transparent foreground.
    if (run.text_gradient || run.text_no_fill || run.text_alpha < 255)
      Attribute(attrs, pango_attr_foreground_alpha_new(run.text_gradient || run.text_no_fill ? 1 :
          std::max(1, run.text_alpha * 257)), first, bytes.size());
    if (run.rgb) {
      const auto rgb = *run.rgb;
      Attribute(attrs, pango_attr_foreground_new(257 * ((rgb >> 16) & 255), 257 * ((rgb >> 8) & 255),
                                                 257 * (rgb & 255)), first, bytes.size());
    }
  };
  int32_t begin = 0;
  const std::string* family = nullptr;
  bool complex = false, underline = false;
  CellSpacing fit;
  std::map<std::string_view, bool> fixed_pitch;
  for (int32_t pos = 0, length = text.size(); pos < length;) {
    const int32_t next = pos;
    UChar32 cp;
    U16_NEXT(text, pos, length, cp);
    const auto& slot = WordFontFamily(run, cp);
    const auto* name = slot.empty() ? &run.family : &slot;
    const bool cs = run.UsesComplexStyle(cp);
    const bool underlined = run.underline != Run::Underline::kNone &&
        (run.underline != Run::Underline::kWords || !u_isUWhiteSpace(cp));
    int32_t look = pos, after = following;
    if (look < length) U16_NEXT(text, look, length, after);
    auto next_fit = WordCellSpacing(block, run, cp, after, run.size ? run.size : fallback.GetFontSize(), fixed_pitch);
    const bool lower = run.small_caps && !run.all_caps && (u_islower(cp) || (u_getCombiningClass(cp) && small_cap));
    const bool next_punctuation = run.no_punctuation_kerning && u_ispunct(cp);
    int pixels = cs && run.complex_half_points ? (run.complex_half_points * 2 + 1) / 3 :
                 run.size ? run.size : fallback.GetFontSize();
    const float descent = underlined && custom_underlines ? WordUnderlineDescent(block, run, cp, pixels) : 0;
    if (lower != small_cap || family != name || complex != cs || underlined != underline || next_fit != fit ||
        punctuation != next_punctuation || descent != extra_descent) {
      if (family) append(begin, next, *family, complex, underline);
      small_cap = lower;
      punctuation = next_punctuation;
      extra_descent = descent;
      fit = next_fit;
      if (cells.empty() ? fit.mode != CellSpacing::kNone : cells.rbegin()->second != fit)
        cells[bytes.size()] = fit;
      underline = underlined;
      begin = next;
      family = name;
      complex = cs;
    }
  }
  if (family) append(begin, text.size(), *family, complex, underline);
}
struct FittedCluster {
  std::shared_ptr<PangoFont> font;
  std::shared_ptr<PangoGlyphString> glyphs;
  PangoRectangle ink, logical;
  double scale = 1, offset = 0;
};

struct RubyBox {
  std::shared_ptr<PangoLayout> base, guide;
  double base_x, guide_x, guide_y, scale;
};

struct CombinedBox {
  std::shared_ptr<PangoLayout> top, bottom, left, right;
  double top_x, bottom_x, right_x, top_y, bottom_y, bracket_y, scale;
};
struct RotatedTextBox {
  std::shared_ptr<PangoLayout> layout;
  int descent;
};
using InlineShape = std::variant<FittedCluster, RubyBox, CombinedBox, RotatedTextBox>;

PangoAttribute* ShapeAttribute(const PangoRectangle& ink, const PangoRectangle& logical, InlineShape shape) {
  return pango_attr_shape_new_with_data(&ink, &logical, new InlineShape(std::move(shape)),
      [](gconstpointer data) -> gpointer { return new InlineShape(*static_cast<const InlineShape*>(data)); },
      [](gpointer data) { delete static_cast<InlineShape*>(data); });
}

PangoAttribute* InlineTextAttribute(const WordRuby* ruby, base::span<const Run> base_runs, const Block& block,
                              PangoLayout* paragraph, const gfx::Font& font, SkColor foreground, int available) {
  auto shape = [&](base::span<const Run> runs) {
    std::shared_ptr<PangoLayout> layout(pango_layout_new(pango_layout_get_context(paragraph)), g_object_unref);
    auto* attrs = pango_attr_list_new();
    std::string text;
    std::map<size_t, CellSpacing> cells;
    std::vector<std::pair<size_t, int32_t>> capitals;
    std::vector<UnderlineSpan> underlines;
    for (const auto& run : runs)
      AppendText(run, run.text, font, text, attrs, block, -1, cells, capitals, underlines, foreground, false);
    pango_layout_set_single_paragraph_mode(layout.get(), true);
    pango_layout_set_text(layout.get(), text.data(), text.size());
    pango_layout_set_attributes(layout.get(), attrs);
    pango_attr_list_unref(attrs);
    return layout;
  };
  if (!ruby && base_runs.front().rotated_text && !base_runs.front().combined) {
    auto layout = shape(base_runs);
    int width, height;
    pango_layout_get_pixel_size(layout.get(), &width, &height);
    const int descent = std::clamp((width + font.GetHeight()) / 2 - font.GetBaseline(), 0, width);
    PangoRectangle bounds{0, (descent - width) * PANGO_SCALE, height * PANGO_SCALE, width * PANGO_SCALE};
    return ShapeAttribute(bounds, bounds, RotatedTextBox{std::move(layout), descent});
  }
  if (!ruby) {
    std::u16string text;
    for (const auto& run : base_runs) text += run.text;
    base::i18n::BreakIterator graphemes(text, base::i18n::BreakIterator::BREAK_CHARACTER);
    std::vector<size_t> boundaries;
    if (graphemes.Init()) while (graphemes.Advance()) boundaries.push_back(graphemes.pos());
    const size_t split = boundaries.empty() ? text.size() : boundaries[(boundaries.size() - 1) / 2];
    std::array<std::vector<Run>, 2> rows;
    size_t offset = 0;
    for (const auto& run : base_runs) {
      const size_t n = offset >= split ? 0 : std::min(run.text.size(), split - offset);
      auto add = [&](size_t row, std::u16string_view value) {
        if (value.empty()) return;
        auto& small = rows[row].emplace_back(run);
        small.size = std::max(1, (run.size ? run.size : font.GetFontSize()) / 2);
        small.complex_half_points /= 2;
        small.text = value;
      };
      std::u16string_view content = run.text;
      add(0, content.substr(0, n));
      add(1, content.substr(n));
      offset += content.size();
    }
    CombinedBox box;
    box.top = shape(rows[0]);
    box.bottom = shape(rows[1]);
    const auto& kind = base_runs.front().combined->brackets;
    std::u16string_view brackets = kind == "round" ? u"()" : kind == "square" ? u"[]" :
        kind == "angle" ? u"〈〉" : kind == "curly" ? u"{}" : u"";
    auto delimiter = [&](std::u16string_view symbol) {
      Run glyph = base_runs.front();
      glyph.text = symbol;
      return shape(base::span_from_ref(glyph));
    };
    box.left = delimiter(brackets.substr(0, std::min<size_t>(1, brackets.size())));
    box.right = delimiter(brackets.substr(brackets.empty() ? 0 : 1));
    int tw, th, bw, bh, lw, lh, rw, rh;
    pango_layout_get_pixel_size(box.top.get(), &tw, &th);
    pango_layout_get_pixel_size(box.bottom.get(), &bw, &bh);
    pango_layout_get_pixel_size(box.left.get(), &lw, &lh);
    pango_layout_get_pixel_size(box.right.get(), &rw, &rh);
    if (rows[1].empty()) bh = th;
    const int body = std::max(tw, bw), width = std::max(1, body + lw + rw);
    const int height = std::max({th + bh, lh, rh});
    const int ascent = (height * 4 + 2) / 5;
    box.top_x = lw + (body - tw) * .5;
    box.bottom_x = lw + (body - bw) * .5;
    box.right_x = lw + body;
    box.top_y = (height - th - bh) * .5 - ascent;
    box.bottom_y = box.top_y + th;
    box.bracket_y = (height - std::max(lh, rh)) * .5 - ascent;
    box.scale = std::min(1., double(available) / width);
    PangoRectangle bounds{0, -ascent * PANGO_SCALE, std::min(width, available) * PANGO_SCALE, height * PANGO_SCALE};
    return ShapeAttribute(bounds, bounds, std::move(box));
  }
  RubyBox box{shape(base_runs), shape(ruby->guides)};
  int bw, bh, gw, gh;
  pango_layout_get_pixel_size(box.base.get(), &bw, &bh);
  pango_layout_get_pixel_size(box.guide.get(), &gw, &gh);
  const int baseline = PANGO_PIXELS(pango_layout_get_baseline(box.base.get()));
  if (ruby->alignment == "rightVertical") {
    // Wrap at grapheme boundaries so combining marks stay with their base.
    pango_layout_set_single_paragraph_mode(box.guide.get(), false);
    auto* attributes = pango_attr_list_copy(pango_layout_get_attributes(box.guide.get()));
    pango_attr_list_insert(attributes, pango_attr_insert_hyphens_new(false));
    pango_layout_set_attributes(box.guide.get(), attributes);
    pango_attr_list_unref(attributes);
    pango_layout_set_wrap(box.guide.get(), PANGO_WRAP_CHAR);
    pango_layout_set_width(box.guide.get(), PANGO_SCALE);
    pango_layout_get_pixel_size(box.guide.get(), &gw, &gh);
    const int width = std::max(1, bw + gw);
    box.base_x = 0;
    box.guide_x = bw;
    box.guide_y = (bh - gh) * .5 - baseline;
    box.scale = std::min(1., double(available) / width);
    const int above = baseline + std::max(0, (gh - bh + 1) / 2);
    PangoRectangle bounds{0, -above * PANGO_SCALE, std::min(available, width) * PANGO_SCALE,
                          std::max(bh, gh) * PANGO_SCALE};
    return ShapeAttribute(bounds, bounds, std::move(box));
  }
  const int width = std::max({1, bw, gw});
  auto distribute = [&](PangoLayout* layout, int& natural) {
    if (natural >= width) return;
    int count;
    const auto* chars = pango_layout_get_log_attrs_readonly(layout, &count);
    const auto boundaries = UNSAFE_BUFFERS(base::span(chars, static_cast<size_t>(count)));
    int gaps = std::ranges::count_if(boundaries, [](const auto& pos) { return pos.is_cursor_position; }) - 2;
    if (gaps < 1) return;
    auto* attrs = pango_attr_list_copy(pango_layout_get_attributes(layout));
    const int space = base::ClampRound(double(width - natural) * PANGO_SCALE /
                                       (gaps + (ruby->alignment == "distributeSpace" ? 1 : 0)));
    pango_attr_list_insert(attrs, pango_attr_letter_spacing_new(space));
    pango_layout_set_attributes(layout, attrs);
    pango_attr_list_unref(attrs);
    pango_layout_get_pixel_size(layout, &natural, nullptr);
  };
  if (ruby->alignment == "distributeLetter" || ruby->alignment == "distributeSpace") {
    distribute(box.guide.get(), gw);
    distribute(box.base.get(), bw);
  }
  const int rise = ruby->raise < 0 ? gh : ruby->raise;
  box.base_x = (width - bw) * .5;
  box.guide_x = ruby->alignment == "left" ? 0 : ruby->alignment == "right" ? width - gw : (width - gw) * .5;
  box.guide_y = -baseline - rise;
  box.scale = std::min(1., double(available) / width);
  PangoRectangle extents{0, -(baseline + rise) * PANGO_SCALE, std::min(width, available) * PANGO_SCALE,
                         (std::max(bh, gh - rise) + rise) * PANGO_SCALE};
  return ShapeAttribute(extents, extents, std::move(box));
}

void DrawInlineShape(cairo_t* cr, PangoAttrShape* attr, gboolean path, gpointer) {
  if (!attr->data) return;
  const auto& shape = *static_cast<const InlineShape*>(attr->data);
  double x, y;
  cairo_get_current_point(cr, &x, &y);
  if (const auto* rotated = std::get_if<RotatedTextBox>(&shape)) {
    cairo_save(cr);
    cairo_translate(cr, x, y + rotated->descent);
    cairo_rotate(cr, -G_PI_2);
    cairo_move_to(cr, 0, 0);
    if (path) pango_cairo_layout_path(cr, rotated->layout.get());
    else pango_cairo_show_layout(cr, rotated->layout.get());
    cairo_restore(cr);
    return;
  }
  if (const auto* box = std::get_if<CombinedBox>(&shape)) {
    cairo_save(cr);
    cairo_translate(cr, x, y);
    cairo_scale(cr, box->scale, 1);
    auto draw = [&](PangoLayout* layout, double left, double top) {
      cairo_move_to(cr, left, top);
      if (path) pango_cairo_layout_path(cr, layout);
      else pango_cairo_show_layout(cr, layout);
    };
    draw(box->top.get(), box->top_x, box->top_y);
    draw(box->bottom.get(), box->bottom_x, box->bottom_y);
    draw(box->left.get(), 0, box->bracket_y);
    draw(box->right.get(), box->right_x, box->bracket_y);
    cairo_restore(cr);
    return;
  }
  if (const auto* ruby = std::get_if<RubyBox>(&shape)) {
    cairo_save(cr);
    cairo_translate(cr, x, y);
    cairo_scale(cr, ruby->scale, 1);
    auto draw = [&](PangoLayout* layout, double left, double top) {
      cairo_move_to(cr, left, top);
      if (path) pango_cairo_layout_path(cr, layout);
      else pango_cairo_show_layout(cr, layout);
    };
    draw(ruby->base.get(), ruby->base_x, -pango_layout_get_baseline(ruby->base.get()) / double(PANGO_SCALE));
    draw(ruby->guide.get(), ruby->guide_x, ruby->guide_y);
    cairo_restore(cr);
    return;
  }
  const auto* cluster = &std::get<FittedCluster>(shape);
  if (cluster->scale <= 0) return;
  cairo_save(cr);
  cairo_translate(cr, x + cluster->offset / PANGO_SCALE, y);
  cairo_scale(cr, cluster->scale, 1);
  cairo_move_to(cr, 0, 0);
  if (path) pango_cairo_glyph_string_path(cr, cluster->font.get(), cluster->glyphs.get());
  else pango_cairo_show_glyph_string(cr, cluster->font.get(), cluster->glyphs.get());
  cairo_restore(cr);
}

// Measure natural Pango clusters before line breaking so inline objects keep
// their own width and fallback fonts contribute their actual advances.
void ApplyCellSpacing(PangoLayout* layout, PangoAttrList* attrs, const std::string& bytes,
                      const std::map<size_t, CellSpacing>& cells, std::map<int, int>& ink_starts, int fit_cell_width) {
  if (cells.empty() && !fit_cell_width) return;
  std::map<int, size_t> fit_groups;
  std::map<size_t, double> fixed_widths;
  std::vector<std::tuple<int, int, int, CellSpacing>> clusters;
  std::map<size_t, double> fit_widths;
  std::map<int, FittedCluster> fitted;
  auto* iter = pango_layout_get_iter(layout);
  do {
    auto* glyphs = pango_layout_iter_get_run_readonly(iter);
    if (!glyphs) continue;
    const auto* line = pango_layout_iter_get_line_readonly(iter);
    const size_t line_start = line->start_index;
    const int indent = pango_layout_get_indent(layout);
    const int cell_extent = std::max(1, fit_cell_width -
        (line->is_paragraph_start ? std::max(0, indent) : -std::min(0, indent)) / PANGO_SCALE);
    if (fit_cell_width && g_slist_find_custom(glyphs->item->analysis.extra_attrs, nullptr, [](gconstpointer data, gconstpointer) {
          return static_cast<const PangoAttribute*>(data)->klass->type == PANGO_ATTR_SHAPE ? 0 : 1;
        })) {
      PangoRectangle box;
      pango_layout_iter_get_run_extents(iter, nullptr, &box);
      fixed_widths[line_start] += box.width;
      continue;
    }
    PangoGlyphItemIter item;
    for (auto valid = pango_glyph_item_iter_init_start(&item, glyphs, bytes.data());
         valid; valid = pango_glyph_item_iter_next_cluster(&item)) {
      auto fit = cells.upper_bound(item.start_index);
      if (!fit_cell_width && (fit == cells.begin() || std::prev(fit)->second.mode == CellSpacing::kNone)) continue;
      int first = std::min(item.start_glyph, item.end_glyph), last = std::max(item.start_glyph, item.end_glyph);
      if (item.end_glyph < item.start_glyph) { ++first; ++last; }
      PangoRectangle ink, rect;
      pango_glyph_string_extents_range(glyphs->glyphs, first, last, glyphs->item->analysis.font, &ink, &rect);
      auto spacing = fit_cell_width ? CellSpacing{CellSpacing::kFitWidth, static_cast<float>(cell_extent)} :
                                      std::prev(fit)->second;
      if (spacing.mode == CellSpacing::kFitWidth && glyphs->item->analysis.font) {
        const auto group = fit_cell_width ? line_start : std::prev(fit)->first;
        fit_groups.emplace(item.start_index, group);
        fit_widths[group] += rect.width;
        auto* copy = pango_glyph_string_new();
        pango_glyph_string_set_size(copy, last - first);
        // SAFETY: The Pango iterator bounds the cluster within this glyph string.
        auto source = UNSAFE_BUFFERS(base::span(glyphs->glyphs->glyphs, size_t(glyphs->glyphs->num_glyphs)));
        const size_t count = static_cast<size_t>(last - first);
        UNSAFE_BUFFERS(base::span(copy->glyphs, count)).copy_from(source.subspan(static_cast<size_t>(first), count));
        std::ranges::fill(UNSAFE_BUFFERS(base::span(copy->log_clusters, count)), 0);
        auto* font = glyphs->item->analysis.font;
        g_object_ref(font);
        fitted.emplace(item.start_index, FittedCluster{{font, g_object_unref}, {copy, pango_glyph_string_free}, ink, rect});
      }
      if (spacing.mode == CellSpacing::kTrimSideBearings) {
        const int left = std::max(0, ink.x);
        const int spare = left + std::max(0, rect.width - ink.x - ink.width);
        const float trim = ink.width ? std::min(spacing.size, spare / float(PANGO_SCALE)) : 0.f;
        if (trim > 0)
          ink_starts[item.start_index] = ink.x + base::ClampRound((spacing.tracking / 2 - trim * left / spare) * PANGO_SCALE);
        spacing.size = spacing.tracking - trim;
        spacing.mode = CellSpacing::kTracking;
      }
      clusters.emplace_back(item.start_index, item.end_index, rect.width, spacing);
    }
  } while (pango_layout_iter_next_run(iter));
  pango_layout_iter_free(iter);
  for (size_t i = 0; i < clusters.size();) {
    auto [start, end, natural, fit] = clusters[i++];
    double pitch = fit.size * PANGO_SCALE;
    double extra = fit.mode == CellSpacing::kTracking ? std::max(double(PANGO_SCALE) - natural, pitch) : pitch - natural;
    if (fit.mode == CellSpacing::kFitWidth) {
      auto found = fitted.find(start);
      if (found == fitted.end()) continue;
      const auto group = fit_groups.at(start);
      const double total = fit_widths[group];
      if (total <= 0) continue;
      if (fit_cell_width) pitch = std::max(double(PANGO_SCALE), pitch - fixed_widths[group]);
      auto& cluster = found->second;
      const double ratio = pitch / total;
      cluster.scale = std::min(1., ratio);
      cluster.offset = std::max(0., natural * (ratio - 1) / 2);
      cluster.logical.width = base::ClampRound(natural * ratio);
      cluster.ink.x = base::ClampRound(cluster.ink.x * cluster.scale + cluster.offset);
      cluster.ink.width = base::ClampRound(cluster.ink.width * cluster.scale);
      auto* shape = ShapeAttribute(cluster.ink, cluster.logical, cluster);
      // A Pango shape repeats per character. Draw the complete original
      // cluster once, retaining zero-width positions for its continuations.
      int next = start + 1;
      while (next < end && U8_IS_TRAIL(bytes[next])) ++next;
      Attribute(attrs, shape, start, next);
      if (next < end) {
        PangoRectangle empty{};
        Attribute(attrs, pango_attr_shape_new(&empty, &empty), next, end);
        Attribute(attrs, pango_attr_allow_breaks_new(false), start, end);
      }
      continue;
    }
    if (fit.mode == CellSpacing::kCell && fit.tracking && pitch > 0)
      extra = std::max(1., std::ceil((natural + fit.tracking * PANGO_SCALE) / pitch)) * pitch - natural;
    if (fit.mode == CellSpacing::kCenterGroup || fit.mode == CellSpacing::kStartGroup) {
      auto count = 1u;
      double width = natural;
      while (i < clusters.size() && end == std::get<0>(clusters[i]) && std::get<3>(clusters[i]) == fit) {
        end = std::get<1>(clusters[i]);
        width += std::get<2>(clusters[i++]);
        ++count;
      }
      extra = (std::ceil(std::max(1.0, width + count * fit.tracking * PANGO_SCALE) / pitch) * pitch - width) / count;
    }
    if (int spacing = base::ClampRound(extra))
      Attribute(attrs, pango_attr_letter_spacing_new(spacing), start, end);
  }
}
// Use the resolved typeface, including fonts embedded in the document.
class MathMetrics {
 public:
  explicit MathMetrics(const gfx::FontList& font)
      : typeface_(font.GetPrimaryFont().platform_font()->GetNativeSkTypeface()), root_size_(font.GetFontSize()) {
    if (!typeface_ || !typeface_->getTableSize(HB_OT_TAG_MATH)) return;
    auto table = [](hb_face_t*, hb_tag_t tag, void* owner) -> hb_blob_t* {
      auto data = static_cast<SkTypeface*>(owner)->copyTableData(tag);
      if (!data) return hb_blob_get_empty();
      const char* bytes = static_cast<const char*>(data->data());
      const unsigned size = base::checked_cast<unsigned>(data->size());
      return hb_blob_create(bytes, size, HB_MEMORY_MODE_READONLY, data.release(),
                            [](void* p) { static_cast<SkData*>(p)->unref(); });
    };
    hb_face_t* face = hb_face_create_for_tables(table, typeface_.get(), nullptr);
    if (hb_ot_math_has_data(face)) {
      units_ = hb_face_get_upem(face);
      font_.reset(hb_font_create(face));
      hb_font_set_scale(font_.get(), units_, units_);
    }
    hb_face_destroy(face);
  }

  int Metric(hb_ot_math_constant_t metric, int pixels, int fallback) const {
    return font_ ? base::ClampRound(double(hb_ot_math_get_constant(font_.get(), metric)) * pixels / units_) : fallback;
  }

  int AxisHeight(const gfx::FontList& font) const {
    return Metric(HB_OT_MATH_CONSTANT_AXIS_HEIGHT, font.GetFontSize(), font.GetBaseline() - font.GetHeight() / 2);
  }

  int ScriptSize(int parent) const {
    if (!font_) return std::max(1, base::ClampRound(parent * .7));
    const auto metric = parent == root_size_ ? HB_OT_MATH_CONSTANT_SCRIPT_PERCENT_SCALE_DOWN :
                                              HB_OT_MATH_CONSTANT_SCRIPT_SCRIPT_PERCENT_SCALE_DOWN;
    const int percent = hb_ot_math_get_constant(font_.get(), metric);
    return std::clamp(base::ClampRound(root_size_ * std::clamp(percent, 1, 100) / 100.), 1, parent);
  }

  int ArgumentSize(int current, int adjustment) const {
    const int script = ScriptSize(root_size_);
    const std::array<int, 3> levels{root_size_, script, ScriptSize(script)};
    const int level = current >= root_size_ ? 0 : current >= script ? 1 : 2;
    return levels[std::clamp(level - adjustment, 0, 2)];
  }

  std::optional<SkPath> StretchGlyph(std::u16string_view text, int pixels, int extent, bool horizontal = false) const {
    if (!font_ || text.empty() || text.size() > 2 || extent <= 0) return {};
    int32_t index = 0;
    UChar32 character;
    U16_NEXT(text, index, static_cast<int32_t>(text.size()), character);
    if (index != static_cast<int32_t>(text.size())) return {};
    SkFont sk_font(typeface_, pixels);
    const auto glyph = sk_font.unicharToGlyph(character);
    if (!glyph) return {};
    const double unit = double(pixels) / units_;
    const auto direction = horizontal ? HB_DIRECTION_LTR : HB_DIRECTION_BTT;
    std::array<hb_ot_math_glyph_variant_t, 16> variants;
    for (unsigned start = 0;;) {
      unsigned count = variants.size();
      const unsigned total = hb_ot_math_get_glyph_variants(font_.get(), glyph, direction,
                                                           start, &count, variants.data());
      for (auto variant : base::span(variants).first(count)) {
        if (variant.advance * unit >= extent) return sk_font.getPath(variant.glyph);
      }
      start += count;
      if (!count || start >= total) break;
    }

    // Vertical assemblies are ordered bottom to top in an OpenType MATH table.
    std::array<hb_ot_math_glyph_part_t, 64> records;
    unsigned count = records.size();
    if (hb_ot_math_get_glyph_assembly(font_.get(), glyph, direction, 0, &count, records.data(), nullptr)
        > records.size() || !count) return {};
    auto parts = base::span(records).first(count);
    const auto overlap = hb_ot_math_get_min_connector_overlap(font_.get(), direction);
    double fixed = overlap, repeated = 0;
    for (const auto& part : parts) {
      const double advance = part.full_advance - overlap;
      if (advance <= 0) return {};
      ((part.flags & HB_OT_MATH_GLYPH_PART_FLAG_EXTENDER) ? repeated : fixed) += advance;
    }
    if (!repeated) return {};
    const int copies = std::max(0, base::ClampCeil((extent / unit - fixed) / repeated));
    if (copies > 512) return {};
    SkPathBuilder assembly;
    float offset = 0;
    for (const auto& part : parts) {
      auto path = sk_font.getPath(part.glyph);
      if (!path) return {};
      const int n = part.flags & HB_OT_MATH_GLYPH_PART_FLAG_EXTENDER ? copies : 1;
      for (int i = 0; i < n; ++i) {
        assembly.addPath(*path, horizontal ? offset : 0, horizontal ? 0 : -offset);
        offset += (part.full_advance - overlap) * unit;
      }
    }
    auto result = assembly.detach();
    if (result.isEmpty()) return {};
    return result;
  }

 private:
  sk_sp<SkTypeface> typeface_;
  int root_size_, units_ = 1;
  std::unique_ptr<hb_font_t, decltype(&hb_font_destroy)> font_{nullptr, hb_font_destroy};
};

// Coordinates are relative to the math axis, shared by all cells in a row.
struct MathBox {
  struct Label { std::u16string_view text; gfx::Rect bounds; gfx::FontList font; bool stretch = false; std::optional<SkPath> glyph; bool horizontal = false; std::optional<uint32_t> rgb; };
  struct Rule { gfx::Point first, last; int thickness = 0; };
  int width = 0, above = 0, below = 0;
  std::optional<int> alignment_point, manual_indent;
  std::vector<int> operators;
  std::vector<Label> labels;
  std::vector<Rule> rules;
  void Place(MathBox child, int x, int y) {
    for (int offset : child.operators) {
      if (operators.size() == 255) break;
      operators.push_back(x + offset);
    }
    if (!alignment_point && child.alignment_point) alignment_point = x + *child.alignment_point;
    width = std::max(width, x + child.width);
    above = std::max(above, child.above - y);
    below = std::max(below, child.below + y);
    for (auto label : child.labels) {
      label.bounds.Offset(x, y);
      labels.push_back(label);
    }
    for (auto rule : child.rules) {
      rule.first.Offset(x, y);
      rule.last.Offset(x, y);
      rules.push_back(rule);
    }
  }
};

gfx::FontList MathFont(const WordMatrix& matrix, const std::string& family, int pixels) {
  if (matrix.fonts) {
    if (auto face = matrix.fonts->Match(family, false, false))
      return gfx::FontList(gfx::Font(gfx::PlatformFont::CreateFromSkTypeface(std::move(face), pixels, std::nullopt)));
  }
  return gfx::FontList({family}, gfx::Font::NORMAL, pixels, gfx::Font::Weight::NORMAL);
}

MathBox MeasureMathCell(const WordMatrix& matrix, base::span<const WordMatrix::Term> cell, const gfx::FontList& font, const MathMetrics& math,
                        int available_width = 0, std::optional<std::u16string_view> slice = {}, float explicit_scale = 1.f) {
  if (cell.size() == 1 && cell.front().kind == WordMatrix::Term::kSizedArgument) {
    const auto& argument = cell.front();
    const int pixels = math.ArgumentSize(font.GetFontSize(), argument.argument_size);
    return MeasureMathCell(matrix, argument.base, font.DeriveWithSizeDelta(pixels - font.GetFontSize()), math,
                           available_width, slice, explicit_scale * pixels / font.GetFontSize());
  }
  const int h = font.GetHeight(), pad = std::max(1, h / 10);
  auto measure = [&](const auto& terms, const gfx::FontList& face) {
    const float scale = explicit_scale * face.GetFontSize() / font.GetFontSize();
    return MeasureMathCell(matrix, terms, face, math, 0, {}, scale);
  };
  MathBox box;
  const int base_axis = math.AxisHeight(font);
  const int text_above = std::clamp(font.GetBaseline() - base_axis, 0, h);
  if (cell.empty() || !std::ranges::all_of(cell, [](const auto& term) { return term.kind == WordMatrix::Term::kPhantom; })) {
    box.above = text_above;
    box.below = h - box.above;
  } else {
    // A zero-height phantom lies on the text baseline, below the math axis.
    box.above = -base_axis;
    box.below = base_axis;
  }
  for (const auto& term : cell) {
    int x = box.width;
    if (term.kind == WordMatrix::Term::kSizedArgument) {
      box.Place(MeasureMathCell(matrix, base::span_from_ref(term), font, math, available_width, slice, explicit_scale), x, 0);
      continue;
    }
    if (term.kind == WordMatrix::Term::kText) {
      auto face = term.family.empty() || term.family == matrix.family ? font : MathFont(matrix, term.family, font.GetFontSize());
      if (term.font_size || term.bold || term.italic)
        face = face.Derive(term.font_size ? std::max(1, base::ClampRound(term.font_size * explicit_scale)) - face.GetFontSize() : 0,
                           term.italic ? gfx::Font::ITALIC : face.GetFontStyle(),
                           term.bold ? gfx::Font::Weight::BOLD : face.GetFontWeight());
      auto text = slice.value_or(term.text);
      const int w = gfx::GetStringWidth(text, face), height = face.GetHeight();
      if (term.alignment_point && !box.alignment_point) box.alignment_point = x;
      const int above = std::clamp(face.GetBaseline() - base_axis, 0, height);
      box.above = std::max(box.above, above);
      box.below = std::max(box.below, height - above);
      box.labels.push_back({text, {x, -above, w, height}, face});
      box.labels.back().rgb = term.rgb;
      box.width += w;
      continue;
    }
    if (term.kind == WordMatrix::Term::kDelimiter || term.kind == WordMatrix::Term::kMatrix ||
        term.kind == WordMatrix::Term::kEquationArray) {
      const bool equations = term.kind == WordMatrix::Term::kEquationArray;
      const bool delimiter = term.kind == WordMatrix::Term::kDelimiter;
      std::vector<std::vector<MathBox>> rows;
      std::vector<int> widths, axes;
      // Word uses twips for exact spacing and half-lines / half-ems for multiples.
      auto spacing = [](int rule, int amount, int unit) {
        const double distance = rule == 3 ? amount / 15.0 :
            unit * (rule == 4 ? amount * .5 : 1 + rule * .5);
        return std::min(32767, base::ClampRound(distance));
      };
      const int row_pitch = spacing(term.row_rule, term.row_spacing, h);
      const int column_gap = spacing(term.column_rule, term.column_gap, font.GetFontSize());
      int height = 0;
      for (const auto& entries : term.rows) {
        auto& row = rows.emplace_back();
        widths.resize(std::max(widths.size(), entries.size()));
        int up = 0, down = 0;
        for (const auto& entry : entries) {
          auto& measured = row.emplace_back(measure(entry, font));
          if (term.kind == WordMatrix::Term::kMatrix && !term.hide_placeholders &&
              std::ranges::all_of(entry, [](const auto& item) { return item.kind == WordMatrix::Term::kText && item.text.empty(); })) {
            measured.width = gfx::GetStringWidth(u"□", font);
            measured.labels.push_back({u"□", {0, -text_above, measured.width, h}, font});
          }
          auto& width = widths[row.size() - 1];
          width = std::max(width, measured.width);
          up = std::max(up, measured.above);
          down = std::max(down, measured.below);
        }
        int axis = height + up;
        if (!axes.empty()) {
          const int requested = axes.back() + row_pitch;
          axis = term.row_rule == 3 ? requested : std::max(axis, requested);
        }
        axes.push_back(axis);
        height = std::max(height, axis + down);
      }
      if (rows.empty()) continue;
      const int axis = delimiter || term.base_justification == "top" ? axes.front() :
                       term.base_justification == "bot" ? axes.back() : height / 2;
      const bool centered = delimiter && !term.match_delimiter;
      const int glyph_height = centered ? 2 * std::max(axis, height - axis) : height;
      const int glyph_top = centered ? -glyph_height / 2 : -axis;
      auto glyph = [&](std::u16string_view text, int at) {
        if (text.empty()) return 0;
        if (term.grow) {
          if (auto path = math.StretchGlyph(text, font.GetFontSize(), glyph_height)) {
            const auto ink = path->computeTightBounds();
            const int width = base::ClampCeil(ink.width());
            const bool fit = term.match_delimiter && ink.height() > 0;
            const int extent = fit ? glyph_height : base::ClampCeil(ink.height());
            const float scale = fit ? glyph_height / ink.height() : 1.f;
            const int top = glyph_top + (glyph_height - extent) / 2;
            auto placement = SkMatrix::ScaleTranslate(1, scale, -ink.left(), -ink.top() * scale);
            box.labels.push_back({text, {at, top, width, extent}, font, false, path->makeTransform(placement)});
            box.above = std::max(box.above, -top);
            box.below = std::max(box.below, top + extent);
            return width;
          }
        }
        const int width = gfx::GetStringWidth(text, font);
        if (width) {
          const int top = term.grow ? glyph_top : -text_above, extent = term.grow ? glyph_height : h;
          box.labels.push_back({text, {at, top, width, extent}, font, term.grow});
          box.above = std::max(box.above, -top);
          box.below = std::max(box.below, top + extent);
        }
        return width;
      };
      int column = x + glyph(term.open, x);
      int surplus = 0;
      if (equations && term.max_distribution && cell.size() == 1) {
        surplus = available_width;
        for (int width : widths) surplus = std::max(0, surplus - width);
      }
      const size_t groups = (widths.size() + 1) / 2;
      const bool flush = term.object_distribution && groups > 1;
      const size_t spaces = flush ? groups - 1 : groups + 1;
      auto distributed = [&](size_t group) {
        return int(int64_t(surplus) * (group + !flush) / spaces);
      };
      std::vector<int> offsets;
      for (size_t c = 0; c < widths.size(); ++c) {
        widths[c] = std::max(widths[c], base::ClampRound(term.minimum_column_twips / 15.0));
        if (c && !equations) column += delimiter ? glyph(term.separator, column) : column_gap;
        offsets.push_back(column + (surplus ? distributed(c / 2) : 0));
        column += widths[c];
      }
      for (size_t r = 0; r < rows.size(); ++r) {
        for (size_t c = 0; c < rows[r].size(); ++c) {
          using J = WordMatrix::Term::Justification;
          auto spec = term.column_ends.upper_bound(c);
          auto align = spec == term.column_ends.end() ? J::kCenter : spec->second;
          if (equations && widths.size() > 1) align = c % 2 ? J::kLeft : J::kRight;
          const int extra = widths[c] - rows[r][c].width;
          const int pos = offsets[c] + (align == J::kRight ? extra : align == J::kLeft ? 0 : extra / 2);
          box.Place(std::move(rows[r][c]), pos, axes[r] - axis);
        }
      }
      box.width = column + surplus + glyph(term.close, column);
      continue;
    }
    if (term.kind == WordMatrix::Term::kBox) {
      box.Place(measure(term.base, font), x, 0);
      continue;
    }
    if (term.kind == WordMatrix::Term::kPhantom) {
      auto body = measure(term.base, font);
      if (!term.phantom_visible) {
        body.labels.clear();
        body.rules.clear();
      }
      if (term.zero_width) body.width = 0;
      if (term.zero_ascent) body.above = -base_axis;
      if (term.zero_descent) body.below = base_axis;
      box.Place(std::move(body), x, 0);
      continue;
    }
    if (term.kind == WordMatrix::Term::kBorderBox) {
      auto body = measure(term.base, font);
      const int inset = std::max(2, font.GetFontSize() / 8);
      const int top = -body.above - inset, bottom = body.below + inset;
      const int right = x + body.width + 2 * inset, mid = (top + bottom) / 2;
      const int center = (x + right) / 2;
      auto rule = [&](size_t i, gfx::Point a, gfx::Point b) {
        if (term.border_rules[i]) box.rules.push_back({a, b, std::max(1, font.GetFontSize() / 16)});
      };
      rule(0, {x, top}, {x, bottom});
      rule(1, {x, top}, {right, top});
      rule(2, {right, top}, {right, bottom});
      rule(3, {x, bottom}, {right, bottom});
      rule(4, {x, mid}, {right, mid});
      rule(5, {center, top}, {center, bottom});
      rule(6, {x, bottom}, {right, top});
      rule(7, {x, top}, {right, bottom});
      box.Place(std::move(body), x + inset, 0);
      box.width = right + 1;
      box.above = std::max(box.above, 1 - top);
      box.below = std::max(box.below, bottom + 1);
      continue;
    }
    if (term.kind == WordMatrix::Term::kOverUnderBar) {
      auto body = measure(term.base, font);
      const int pixels = font.GetFontSize();
      const bool above = term.group_above;
      const int gap = std::max(0, math.Metric(above ? HB_OT_MATH_CONSTANT_OVERBAR_VERTICAL_GAP :
          HB_OT_MATH_CONSTANT_UNDERBAR_VERTICAL_GAP, pixels, pad));
      const int thickness = std::max(1, math.Metric(above ? HB_OT_MATH_CONSTANT_OVERBAR_RULE_THICKNESS :
          HB_OT_MATH_CONSTANT_UNDERBAR_RULE_THICKNESS, pixels, 1));
      const int extra = std::max(0, math.Metric(above ? HB_OT_MATH_CONSTANT_OVERBAR_EXTRA_ASCENDER :
          HB_OT_MATH_CONSTANT_UNDERBAR_EXTRA_DESCENDER, pixels, 0));
      const int y = above ? -body.above - gap - thickness : body.below + gap;
      const int width = std::max(1, body.width);
      box.Place(std::move(body), x, 0);
      box.rules.push_back({{x, y}, {x + width - 1, y}, thickness});
      box.width = x + width;
      if (above) box.above = std::max(box.above, extra - y);
      else box.below = std::max(box.below, y + thickness + extra);
      continue;
    }
    if (term.kind == WordMatrix::Term::kGroupChar) {
      auto body = measure(term.base, font);
      if (term.text.empty()) { box.Place(std::move(body), x, 0); continue; }
      auto path = math.StretchGlyph(term.text, font.GetFontSize(), body.width, true);
      if (!path) {
        SkFont face(font.GetPrimaryFont().platform_font()->GetNativeSkTypeface(), font.GetFontSize());
        int32_t index = 0;
        UChar32 ch;
        U16_NEXT(term.text, index, static_cast<int32_t>(term.text.size()), ch);
        if (auto glyph = face.unicharToGlyph(ch)) path = face.getPath(glyph);
      }
      const SkRect ink = path ? path->computeTightBounds() : SkRect::MakeEmpty();
      const int span = std::max({1, body.width, base::ClampCeil(ink.width())});
      const int height = ink.isEmpty() ? font.GetHeight() : base::ClampCeil(ink.height());
      const int mark_y = term.group_above ? -body.above - height : body.below;
      const int shift = term.group_above == term.group_align_top ?
          math.AxisHeight(font) - mark_y - (term.group_above ? height : 0) : 0;
      const int left = x + (span - body.width) / 2;
      box.Place(std::move(body), left, shift);
      gfx::Rect bounds(x, mark_y + shift, span, height);
      if (!ink.isEmpty()) {
        const float scale = span / ink.width();
        auto fit = SkMatrix::ScaleTranslate(scale, 1, -ink.left() * scale, -ink.top());
        box.labels.push_back({term.text, bounds, font, false, path->makeTransform(fit)});
      } else box.labels.push_back({term.text, bounds, font, true, {}, true});
      box.width = x + span;
      box.above = std::max(box.above, -bounds.y());
      box.below = std::max(box.below, bounds.bottom());
      continue;
    }
    if (term.kind == WordMatrix::Term::kAccent) {
      auto body = measure(term.base, font);
      const int width = std::max(body.width, pad * 2);
      const int bottom = -body.above;
      box.Place(std::move(body), x, 0);
      if (term.text.empty()) continue;
      SkFont face(font.GetPrimaryFont().platform_font()->GetNativeSkTypeface(), font.GetFontSize());
      int32_t at = 0;
      UChar32 code;
      U16_NEXT(term.text, at, static_cast<int32_t>(term.text.size()), code);
      const auto glyph = face.unicharToGlyph(code);
      auto path = glyph ? face.getPath(glyph) : std::nullopt;
      if (path && !path->getBounds().isEmpty()) {
        auto bounds = path->getBounds();
        const bool stretch = code == 0x302 || code == 0x303 || code == 0x305 ||
                             code == 0x20d6 || code == 0x20d7;
        const float w = stretch ? width : bounds.width();
        const int height = base::ClampCeil(bounds.height());
        auto placement = SkMatrix::ScaleTranslate(w / bounds.width(), 1, -bounds.left() * w / bounds.width(), -bounds.top());
        box.labels.push_back({{}, {x + base::ClampRound((width - w) / 2), bottom - height,
                                  base::ClampCeil(w), height}, font, false, path->makeTransform(placement)});
        box.above = std::max(box.above, height - bottom);
      } else {
        const auto small = MathFont(matrix, matrix.family, math.ScriptSize(font.GetFontSize()));
        std::u16string_view mark = term.text;
        if (code == 0x302) mark = u"ˆ";
        if (code == 0x20d7) mark = u"→";
        box.labels.push_back({mark, {x, bottom - small.GetHeight(), width, small.GetHeight()}, small});
        box.above = std::max(box.above, small.GetHeight() - bottom);
      }
      box.width = std::max(box.width, x + width);
      continue;
    }
    if (term.kind == WordMatrix::Term::kLowerLimit || term.kind == WordMatrix::Term::kUpperLimit) {
      auto body = measure(term.base, font);
      const auto small = MathFont(matrix, matrix.family, math.ScriptSize(font.GetFontSize()));
      auto limit = measure(term.sub, small);
      const int span = std::max(body.width, limit.width);
      const int left = x + (span - body.width) / 2;
      const int limit_left = x + (span - limit.width) / 2;
      const int pixels = font.GetFontSize();
      const bool lower = term.kind == WordMatrix::Term::kLowerLimit;
      const int gap = math.Metric(lower ? HB_OT_MATH_CONSTANT_LOWER_LIMIT_GAP_MIN :
                                          HB_OT_MATH_CONSTANT_UPPER_LIMIT_GAP_MIN, pixels, pad);
      const int baseline_delta = math.AxisHeight(font) - math.AxisHeight(small);
      const int axis = lower ? std::max(body.below + gap + limit.above, baseline_delta +
                                         math.Metric(HB_OT_MATH_CONSTANT_LOWER_LIMIT_BASELINE_DROP_MIN, pixels, 0)) :
                               std::min(-body.above - gap - limit.below, baseline_delta -
                                         math.Metric(HB_OT_MATH_CONSTANT_UPPER_LIMIT_BASELINE_RISE_MIN, pixels, 0));
      box.Place(std::move(body), left, 0);
      box.Place(std::move(limit), limit_left, axis);
      continue;
    }
    if (term.kind == WordMatrix::Term::kFunction) {
      box.Place(measure(term.base, font), x, 0);
      box.Place(measure(term.sub, font), box.width + pad, 0);
      continue;
    }
    if (term.kind == WordMatrix::Term::kNary) {
      auto body = measure(term.base, font);
      const int pixels = font.GetFontSize();
      const int extent = term.grow ? std::clamp(body.above + body.below, pixels + pixels / 4, std::max(512, pixels * 2)) : pixels;
      const auto face = MathFont(matrix, matrix.family, extent);
      const auto small = MathFont(matrix, matrix.family, math.ScriptSize(pixels));
      auto sub = measure(term.sub, small);
      auto sup = measure(term.sup, small);
      int width = gfx::GetStringWidth(term.text, face);
      const int span = term.stacked_limits ? std::max({width, sub.width, sup.width}) : width;
      const int above = face.GetBaseline() - math.AxisHeight(face);
      const int below = face.GetHeight() - above;
      box.labels.push_back({term.text, {x + (span - width) / 2, -above, width, face.GetHeight()}, face});
      box.above = std::max(box.above, above);
      box.below = std::max(box.below, below);
      box.width = x + span;
      if (!term.sup.empty()) {
        const int left = term.stacked_limits ? (span - sup.width) / 2 : span;
        const int baseline = term.stacked_limits ? -above - pad - sup.below : -above / 2;
        box.Place(std::move(sup), x + left, baseline);
      }
      if (!term.sub.empty()) {
        const int left = term.stacked_limits ? (span - sub.width) / 2 : span;
        const int baseline = term.stacked_limits ? below + pad + sub.above : below / 2 + small.GetHeight() / 3;
        box.Place(std::move(sub), x + left, baseline);
      }
      box.Place(std::move(body), box.width + pad, 0);
      continue;
    }
    if (term.kind == WordMatrix::Term::kRadical) {
      auto body = measure(term.base, font);
      const int top = -body.above - 2 * pad, bottom = body.below - pad;
      if (!term.degree.empty()) {
        auto small = font.DeriveWithSizeDelta(math.ArgumentSize(font.GetFontSize(), -2) - font.GetFontSize());
        auto degree = measure(term.degree, small);
        const int offset = (top + bottom) / 2 - degree.below;
        box.Place(std::move(degree), x, offset);
        x = box.width;
      }
      const int shoulder = x + 3 * pad, foot = shoulder + 2 * pad, bar = foot + 4 * pad;
      box.rules.push_back({{x, 0}, {shoulder, -pad}});
      box.rules.push_back({{shoulder, -pad}, {foot, bottom}});
      box.rules.push_back({{foot, bottom}, {bar, top}});
      box.rules.push_back({{bar, top}, {bar + body.width + 2 * pad, top}});
      box.Place(std::move(body), bar + pad, 0);
      box.width += pad;
      box.above = std::max(box.above, 1 - top);
      continue;
    }
    if (term.kind == WordMatrix::Term::kScript || term.kind == WordMatrix::Term::kPreScript) {
      auto base = measure(term.base, font);
      const bool before = term.kind == WordMatrix::Term::kPreScript;
      const int pixels = font.GetFontSize();
      const auto small = MathFont(matrix, matrix.family, math.ScriptSize(pixels));
      const int small_axis = math.AxisHeight(small);
      int rise = math.Metric(HB_OT_MATH_CONSTANT_SUPERSCRIPT_SHIFT_UP, pixels, std::max(h / 3, base.above - h / 8) + base_axis - small_axis) - base_axis + small_axis;
      int drop = math.Metric(HB_OT_MATH_CONSTANT_SUBSCRIPT_SHIFT_DOWN, pixels, std::max(h / 4, base.below - h / 8) - base_axis + small_axis) + base_axis - small_axis;
      auto upper = measure(term.sup, small);
      auto lower = measure(term.sub, small);
      if (!term.sup.empty()) {
        rise = std::max(rise, upper.below - base_axis + math.Metric(HB_OT_MATH_CONSTANT_SUPERSCRIPT_BOTTOM_MIN, pixels, 0));
        rise = std::max(rise, base.above + small_axis - math.Metric(HB_OT_MATH_CONSTANT_SUPERSCRIPT_BASELINE_DROP_MAX, pixels, h));
      }
      if (!term.sub.empty() && !term.sup.empty()) {
        const int gap = math.Metric(HB_OT_MATH_CONSTANT_SUB_SUPERSCRIPT_GAP_MIN, pixels, pad);
        drop = std::max(drop, gap + upper.below + lower.above - rise);
      }
      const int pre_width = before ? std::max(upper.width, lower.width) : 0;
      const int upper_x = before ? x + pre_width - upper.width : x + base.width;
      const int lower_x = before ? x + pre_width - lower.width : x + base.width;
      box.Place(std::move(base), x + pre_width, 0);
      if (!term.sup.empty()) box.Place(std::move(upper), upper_x, -rise);
      if (!term.sub.empty()) box.Place(std::move(lower), lower_x, drop);
      continue;
    }
    const auto fraction_font = term.small_fraction ?
        MathFont(matrix, matrix.family, math.ScriptSize(font.GetFontSize())) : font;
    const float scale = explicit_scale * fraction_font.GetFontSize() / font.GetFontSize();
    auto top = MeasureMathCell(matrix, term.numerator, fraction_font, math, 0, {}, scale);
    auto bottom = MeasureMathCell(matrix, term.denominator, fraction_font, math, 0, {}, scale);
    if (term.kind == WordMatrix::Term::kLinear || term.kind == WordMatrix::Term::kSkewed) {
      const int shift = term.kind == WordMatrix::Term::kSkewed ? h / 4 : 0;
      box.Place(std::move(top), x, -shift);
      const int slash = gfx::GetStringWidth(u"⁄", font);
      box.labels.push_back({u"⁄", {box.width, -text_above, slash, h}, font});
      box.Place(std::move(bottom), box.width + slash, shift);
    } else {
      const int w = std::max(top.width, bottom.width) + 2 * pad;
      const int top_x = x + (w - top.width) / 2, top_y = -math.Metric(HB_OT_MATH_CONSTANT_FRACTION_NUMERATOR_GAP_MIN, font.GetFontSize(), pad) - top.below;
      const int bottom_x = x + (w - bottom.width) / 2, bottom_y = math.Metric(HB_OT_MATH_CONSTANT_FRACTION_DENOMINATOR_GAP_MIN, font.GetFontSize(), pad) + bottom.above;
      box.Place(std::move(top), top_x, top_y);
      box.Place(std::move(bottom), bottom_x, bottom_y);
      if (term.kind == WordMatrix::Term::kBar) box.rules.push_back({{x, 0}, {x + w - 1, 0}});
      box.width = x + w;
    }
  }
  return box;
}
// Keep composite objects intact. Only top-level operators and explicit
// breaks are candidates for wrapping an individual display equation.
std::vector<MathBox> MeasureDisplayRows(const WordMatrix& matrix, base::span<const WordMatrix::Term> line,
                                        const gfx::FontList& font, const MathMetrics& math, int width) {
  auto full = MeasureMathCell(matrix, line, font, math, width);
  std::vector<MathBox> rows;
  if ((!width || full.width <= width) && !std::ranges::any_of(line, &WordMatrix::Term::manual_break)) {
    rows.push_back(std::move(full));
    return rows;
  }
  MathBox row, chunk, repeated, leading, wrapped_leading;
  auto flush = [&](int next_repeat_width = 0) {
    if (!leading.width && !chunk.width && chunk.labels.empty() && chunk.rules.empty()) return;
    int indent = row.manual_indent.value_or(rows.empty() || matrix.wrap_right || matrix.wrap_indent >= width ? 0 : matrix.wrap_indent);
    if (row.width && (width && row.width + leading.width + chunk.width + next_repeat_width > width - indent)) {
      if (repeated.width) row.Place(std::move(repeated), row.width, 0);
      if (wrapped_leading.width) leading = std::move(wrapped_leading);
      rows.push_back(std::move(row));
      row = {};
    }
    if (leading.width) row.Place(std::move(leading), row.width, 0);
    leading = {};
    wrapped_leading = {};
    row.Place(std::move(chunk), row.width, 0);
    chunk = {};
    repeated = {};
  };
  bool has_operand = false;
  for (size_t i = 0; i < line.size(); ++i) {
    auto term = line.subspan(i, 1u);
    if (term.front().manual_break) {
      flush();
      if (row.width) {
        rows.push_back(std::move(row));
        row = {};
        const auto index = term.front().break_alignment;
        const auto& first = rows.front().operators;
        row.manual_indent = index && index <= first.size() ? first[index-1] : 0;
      }
      has_operand = false;
    }
    if (term.front().kind != WordMatrix::Term::kText) {
      chunk.Place(MeasureMathCell(matrix, term, font, math, width), chunk.width, 0);
      has_operand = true;
      continue;
    }
    std::u16string_view text = term.front().text;
    while (!text.empty()) {
      const size_t pos = text.find_first_of(WordMatrix::kBreakOperators);
      if (pos != 0) {
        auto token = text.substr(0, pos);
        chunk.Place(MeasureMathCell(matrix, term, font, math, width, token), chunk.width, 0);
        text.remove_prefix(token.size());
        const auto last = token.find_last_not_of(u" \t");
        if (last != token.npos)
          has_operand = u_charType(token[last]) != U_START_PUNCTUATION && token[last] != u',' && token[last] != u';';
        continue;
      }
      const bool binary = has_operand;
      auto op = MeasureMathCell(matrix, term, font, math, width, text.substr(0, 1));
      op.operators.push_back(0);
      if (binary && matrix.break_binary != "after") {
        const bool repeat = matrix.break_binary == "repeat";
        const bool minus = text.front() == u'-' || text.front() == u'−';
        MathBox trailing;
        if (repeat)
          trailing = minus && matrix.break_subtraction == "+-" ? MeasureMathCell(matrix, term, font, math, width, u"+") : op;
        flush(trailing.width);
        repeated = std::move(trailing);
        if (repeat && minus && matrix.break_subtraction == "-+")
          wrapped_leading = MeasureMathCell(matrix, term, font, math, width, u"+");
      }
      if (binary && matrix.break_binary == "repeat") leading = std::move(op);
      else chunk.Place(std::move(op), chunk.width, 0);
      if (binary && matrix.break_binary == "after") flush();
      has_operand = false;
      text.remove_prefix(1);
    }
  }
  flush();
  rows.push_back(std::move(row));
  return rows;
}
}  // namespace

gfx::Size LayoutWordMatrix(const WordMatrix& matrix, gfx::Canvas* canvas, gfx::Size bounds, int* baseline,
                           std::vector<int>* row_bottoms, int layout_width) {
  const int pixels = matrix.font_size > 0 ? matrix.font_size : 16;
  const auto font = MathFont(matrix, matrix.family, pixels);
  const MathMetrics math(font);
  const int extent = layout_width ? layout_width : bounds.width();
  const int left_margin = extent >= matrix.left_margin + matrix.right_margin ? matrix.left_margin : 0;
  const int right_margin = matrix.right_margin <= extent ? matrix.right_margin : std::min(96, std::max(0, extent - 1));
  const int available = extent ? std::max(1, extent - left_margin - right_margin) : 0;
  auto cell = MeasureMathCell(matrix, matrix.expression, font, math, available);
  if (!matrix.display_lines.empty()) {
    struct Row { MathBox box; bool continuation; int aligned_width; };
    std::vector<Row> rows;
    int left = 0, right = 0;
    bool wrapped = false;
    for (const auto& line : matrix.display_lines) {
      auto measured = MeasureDisplayRows(matrix, line, font, math, available);
      wrapped |= measured.size() > 1;
      int aligned_width = measured.front().width;
      for (const auto& row : measured) {
        if (row.manual_indent) aligned_width = std::max(aligned_width, *row.manual_indent + row.width);
      }
      const int anchor = matrix.justification == "centerGroup" ? measured.front().alignment_point.value_or(0) : 0;
      left = std::max(left, anchor);
      right = std::max(right, aligned_width - anchor);
      for (size_t i = 0; i < measured.size(); ++i)
        rows.push_back({std::move(measured[i]), i != 0, aligned_width});
    }
    const int width = std::max(left + right, wrapped || left_margin || right_margin ? available : 0);
    int top = -rows.front().box.above;
    int first_line_x = 0;
    for (auto& [row, continuation, aligned_width] : rows) {
      int x = 0;
      if (continuation && row.manual_indent) x = first_line_x + *row.manual_indent;
      else if (continuation) {
        if (matrix.wrap_right) x = std::max(0, width - row.width);
        else if (matrix.wrap_indent < width) x = std::min(matrix.wrap_indent, std::max(0, width - row.width));
      } else if (matrix.justification == "center") x = (width - aligned_width) / 2;
      else if (matrix.justification == "right") x = width - aligned_width;
      else if (matrix.justification == "centerGroup") x = (width - left - right) / 2 + left - row.alignment_point.value_or(0);
      if (!continuation) first_line_x = x;
      const int axis = top + row.above;
      top = axis + row.below;
      cell.Place(std::move(row), left_margin + x, axis);
      if (row_bottoms) row_bottoms->push_back(top);
    }
    if (row_bottoms) for (auto& bottom : *row_bottoms) bottom += cell.above;
    cell.width = std::max(cell.width, left_margin + width + right_margin);
  }
  const gfx::Size size(cell.width, cell.above + cell.below);
  if (baseline) *baseline = cell.above + math.AxisHeight(font);
  if (!canvas || size.IsEmpty()) return size;
  canvas->Save();
  canvas->Scale(float(bounds.width()) / size.width(), float(bounds.height()) / size.height());
  const SkColor ink = SK_ColorBLACK | matrix.rgb.value_or(0);
  constexpr int flags = gfx::Canvas::TEXT_ALIGN_CENTER | gfx::Canvas::NO_ELLIPSIS;
  const gfx::Vector2d origin(0, cell.above);
  for (const auto& label : cell.labels) {
    const auto& face = label.font;
    auto rect = label.bounds + origin;
    if (label.glyph) {
      cc::PaintFlags paint;
      paint.setAntiAlias(true);
      paint.setColor(ink);
      canvas->DrawPath(label.glyph->makeOffset(rect.x(), rect.y()), paint);
    } else if (label.stretch) {
      canvas->Save();
      canvas->Translate(rect.OffsetFromOrigin());
      const int width = label.horizontal ? std::max(1, gfx::GetStringWidth(label.text, face)) : rect.width();
      canvas->Scale(label.horizontal ? float(rect.width()) / width : 1.f, float(rect.height()) / face.GetHeight());
      canvas->DrawStringRectWithFlags(label.text, face, ink, gfx::Rect(width, face.GetHeight()), flags);
      canvas->Restore();
    } else canvas->DrawStringRectWithFlags(label.text, face, label.rgb ? SK_ColorBLACK | *label.rgb : ink, rect, flags);
  }
  for (const auto& rule : cell.rules) {
    if (rule.thickness && rule.first.y() != rule.last.y()) {
      cc::PaintFlags stroke;
      stroke.setColor(ink);
      stroke.setStrokeWidth(rule.thickness);
      stroke.setAntiAlias(true);
      canvas->DrawLine(gfx::PointF(rule.first + origin), gfx::PointF(rule.last + origin), stroke);
    } else if (rule.thickness) {
      const auto start = rule.first + origin;
      canvas->FillRect({start.x(), start.y(), rule.last.x() - rule.first.x() + 1, rule.thickness}, ink);
    } else canvas->DrawLine(rule.first + origin, rule.last + origin, ink);
  }
  canvas->Restore();
  return size;
}

WordInlineLayout::WordInlineLayout(const Block& block, gfx::Insets insets, int width, int max_image_height,
                                   int first_indent, WordMetrics& metrics) {
  const int available = std::max(1, width - insets.width());
  left_inset_ = insets.left();
  auto* context = pango_font_map_create_context(WordFontMap(block.embedded_fonts));
  pango_context_set_base_dir(context, block.bidi ? PANGO_DIRECTION_RTL : PANGO_DIRECTION_LTR);
  pango_cairo_context_set_shape_renderer(context, DrawInlineShape, nullptr, nullptr);
  layout_.reset(pango_layout_new(context), g_object_unref);
  g_object_unref(context);
  auto* layout = layout_.get();
  pango_layout_set_auto_dir(layout, false);
  pango_layout_set_wrap(layout, block.break_latin_words ? PANGO_WRAP_CHAR :
                        block.shape_horizontal_overflow.has_value() ? PANGO_WRAP_WORD : PANGO_WRAP_WORD_CHAR);
  const int wrap_width = block.wrap_text_in_shape ? available * PANGO_SCALE : -1;
  pango_layout_set_width(layout, wrap_width);
  pango_layout_set_indent(layout, first_indent * PANGO_SCALE);
  const auto alignment = block.DisplayAlignment();
  pango_layout_set_justify(layout, alignment == "justified");
  pango_layout_set_alignment(layout, (alignment == "right" || (alignment == "justified" && block.bidi)) ? PANGO_ALIGN_RIGHT :
                                     alignment == "center" ? PANGO_ALIGN_CENTER : PANGO_ALIGN_LEFT);
  auto* attrs = pango_attr_list_new();
  const auto font = BlockFont(block).GetPrimaryFont();
  FontDescription base_font(pango_font_description_new(), pango_font_description_free);
  pango_font_description_set_family(base_font.get(), WordPangoFamily(block, font.GetFontName()).c_str());
  pango_font_description_set_absolute_size(base_font.get(), font.GetFontSize() * PANGO_SCALE);
  pango_layout_set_font_description(layout, base_font.get());
  std::string bytes;
  if (color_utils::IsDark(SK_ColorBLACK | block.ParagraphPaper())) foreground_ = SK_ColorWHITE;
  std::vector<int> page_breaks, column_breaks;
  std::map<int, float> leading_marks;
  std::vector<std::pair<int, int>> hanging_marks;
  struct EmphasisRange { size_t begin, end; char16_t glyph; bool below; gfx::FontList font; SkColor color; };
  std::vector<EmphasisRange> emphasis_ranges;
  std::map<size_t, Run::Clear> clears;
  // Map UTF-8 byte indices back to document offsets. Objects occupy no
  // editable text and a page field may have a different displayed length.
  std::map<size_t, size_t> resets;
  size_t offset = 0, display_offset = 0;
  std::vector<size_t> hyphens;
  if (block.auto_hyphenation && !block.suppress_hyphens) {
    if (metrics.field_values.empty()) hyphens = ParagraphBreakOptions(block, block.runs).hyphens;
    else {
      auto runs = block.runs;
      for (const auto& [r, value] : metrics.field_values) if (r < runs.size()) runs[r].text = value;
      hyphens = ParagraphBreakOptions(block, runs).hyphens;
    }
  }
  auto point = hyphens.begin();
  struct TextBorder { int begin, end; std::shared_ptr<const ParagraphBorder> border; };
  std::vector<TextBorder> borders;
  std::vector<size_t> prohibited_bytes;
  std::vector<UnderlineSpan> underlines;
  std::map<size_t, int> image_widths;
  std::map<size_t, std::vector<int>> math_breaks;
  metrics.math_layout_width = available;
  std::map<size_t, CellSpacing> cells;
  // The following character can belong to another styled run or a displayed field.
  std::vector<int32_t> following(block.runs.size(), -1);
  int32_t next = -1;
  size_t next_picture = block.pictures.size();
  for (size_t r = block.runs.size(); r > 0; --r) {
    while (next_picture && block.pictures[next_picture - 1].before_run == r) {
      next = -1;
      --next_picture;
    }
    following[r - 1] = next;
    auto field = metrics.field_values.find(r - 1);
    const auto& text = field == metrics.field_values.end() ? block.runs[r - 1].text : field->second;
    if (!text.empty()) {
      int32_t zero = 0;
      U16_NEXT(text, zero, static_cast<int32_t>(text.size()), next);
    }
  }
  int32_t prior_character = -1;
  for (size_t r = 0; r <= block.runs.size(); ++r) {
    while (images_.size() < block.pictures.size() && block.pictures[images_.size()].before_run == r) {
      prior_character = -1;
      const auto& object = block.pictures[images_.size()];
      int object_baseline = 0;
      std::vector<int> row_bottoms;
      auto size = object.matrix ? LayoutWordMatrix(*object.matrix, nullptr, {available, 0}, &object_baseline, &row_bottoms) :
                                  InlineObjectSize(object, &object_baseline);
      if (object.note_rule != InlinePicture::NoteRule::kNone) {
        size.set_width(object.note_rule == InlinePicture::NoteRule::kContinuation ? available : std::max(1, available / 3));
        if (!size.height()) size.set_height(font.GetHeight());
      }
      int tallest = size.height();
      if (row_bottoms.size() > 1) {
        tallest = row_bottoms.front();
        for (size_t i = 1; i < row_bottoms.size(); ++i) tallest = std::max(tallest, row_bottoms[i] - row_bottoms[i - 1]);
      }
      const double scale = std::min({1., double(available) / std::max(1, size.width()), double(max_image_height) / std::max(1, tallest)});
      if (row_bottoms.size() > 1) {
        row_bottoms.pop_back();
        for (auto& bottom : row_bottoms) bottom = base::ClampRound(bottom * scale);
        math_breaks.emplace(images_.size(), std::move(row_bottoms));
      }
      if (object.matrix) object_text_[bytes.size()] = base::UTF16ToUTF8(object.description);
      const int w = std::max(1, base::ClampRound(size.width() * scale));
      const int h = std::max(1, base::ClampRound(size.height() * scale));
      image_widths[r] += w;
      int descent = object.matrix || object.form_choices ? std::clamp(base::ClampRound((size.height() - object_baseline) * scale), 0, h) : base::ClampRound(object.effect_extent.bottom() * scale);
      descent -= base::ClampRound(object.word_position * (2. / 3));
      PangoRectangle box{0, (descent - h) * PANGO_SCALE, w * PANGO_SCALE, h * PANGO_SCALE};
      if (!cells.empty() && cells.rbegin()->second.mode != CellSpacing::kNone) cells[bytes.size()] = {};
      images_.push_back(bytes.size());
      display_only_.emplace_back(bytes.size(), 3);
      bytes += "\xEF\xBF\xBC";
      Attribute(attrs, pango_attr_shape_new(&box, &box), images_.back(), bytes.size());
      metrics.picture_bounds.emplace_back(0, descent, w, h);
      resets[bytes.size()] = offset;
    }
    if (r == block.runs.size()) break;
    const auto& run = block.runs[r];
    if (run.math_source) {
      prior_character = -1;
      run_positions_.emplace_back(run.origin, images_.empty() ? bytes.size() : images_.back());
      offset += run.text.size();
      display_offset += run.text.size();
      while (point != hyphens.end() && *point <= display_offset) ++point;
      resets[bytes.size()] = offset;
      continue;
    }
    if (run.ruby || run.combined || run.rotated_text) {
      prior_character = -1;
      const size_t start = r;
      const size_t begin = bytes.size();
      auto& source = object_text_[begin];
      do {
        run_positions_.emplace_back(block.runs[r].origin, begin);
        source += base::UTF16ToUTF8(block.runs[r].text);
        offset += block.runs[r].text.size();
        display_offset += block.runs[r].text.size();
        ++r;
      } while (r < block.runs.size() && (run.ruby ? block.runs[r].ruby == run.ruby :
               run.combined && !run.combined->id.empty() && block.runs[r].combined == run.combined && !block.runs[r].ruby) &&
               (images_.size() == block.pictures.size() || block.pictures[images_.size()].before_run != r));
      const auto runs = base::span(block.runs).subspan(start, r - start);
      --r;
      while (point != hyphens.end() && *point <= display_offset) ++point;
      bytes += "\xEF\xBF\xBC";
      display_only_.emplace_back(begin, 3);
      if (!cells.empty()) cells[begin] = {};
      Attribute(attrs, InlineTextAttribute(run.ruby.get(), runs, block, layout, font, foreground_, available), begin, bytes.size());
      resets[bytes.size()] = offset;
      if (run.bookmark_link >= 0) links_.push_back({begin, bytes.size(), run.bookmark_link});
      continue;
    }
    auto field = metrics.field_values.find(r);
    const auto begin = bytes.size();
    run_positions_.emplace_back(run.origin, begin);
    std::u16string_view displayed = field == metrics.field_values.end() ? run.text : field->second;
    std::u16string soft_breaks;
    if (block.justify_soft_breaks && alignment == "justified" && !run.hard_page_break && !run.column_break && displayed.contains(u'\n')) {
      soft_breaks = displayed;
      std::ranges::replace(soft_breaks, u'\n', u'\u2028');  // Line separators keep Pango's paragraph open.
      displayed = soft_breaks;
    }
    auto marks = block.HangsPunctuation() && !block.mark.drawing_text ? WordHangingPunctuation(run) : std::u16string_view();
    const bool compress_leading = block.compress_start_punctuation && !(block.word_grid.preserve_punctuation && run.snap_to_grid) && !WordHangingPunctuation(run).empty();
    auto ranges = WordRtlRanges(run, displayed, prior_character, following[r]);
    auto rtl_range = ranges.begin();
    bool override_brackets = false;
    auto control = [&](std::string_view mark, size_t source) {
      display_only_.emplace_back(bytes.size(), mark.size());
      bytes += mark;
      resets[bytes.size()] = offset + std::min(source, run.text.size());
    };
    std::vector<gfx::Range> turned;
    std::optional<Run> glyph;
    if (block.rotate_cell_east_asian && !displayed.empty()) {
      base::i18n::BreakIterator chars(displayed, base::i18n::BreakIterator::BREAK_CHARACTER);
      if (chars.Init()) while (chars.Advance()) {
        int32_t pos = chars.prev(), cp;
        U16_NEXT(displayed, pos, static_cast<int32_t>(chars.pos()), cp);
        const int east_asian_width = u_getIntPropertyValue(cp, UCHAR_EAST_ASIAN_WIDTH);
        if (east_asian_width == U_EA_WIDE || east_asian_width == U_EA_FULLWIDTH || east_asian_width == U_EA_HALFWIDTH)
          turned.emplace_back(chars.prev(), chars.pos());
      }
      if (!turned.empty()) {
        glyph.emplace(run);
        glyph->rotated_text = true;
      }
    }
    auto cluster = turned.begin();
    auto append_span = [&](size_t first, size_t last, int32_t next_cp) {
      while (first < last) {
        const bool rtl = rtl_range != ranges.end() && rtl_range->start() <= first;
        const size_t end = rtl_range == ranges.end() ? last :
            std::min<size_t>(last, rtl ? rtl_range->end() : rtl_range->start());
        if (rtl && first == rtl_range->start()) {
          // Right-to-left marks resolve adjacent weak characters at paragraph
          // level. Keep a marked bracket from pairing with a bracket outside it.
          override_brackets = false;
          for (int32_t pos = first, limit = rtl_range->end(); pos < limit;) {
            int32_t cp;
            U16_NEXT(displayed, pos, limit, cp);
            if (u_getIntPropertyValue(cp, UCHAR_BIDI_PAIRED_BRACKET_TYPE) != U_BPT_NONE) {
              override_brackets = true;
              break;
            }
          }
          control("\xe2\x80\x8f", first);  // RLM
          if (override_brackets) control("\xe2\x80\xae", first);  // RLO
        }
        int32_t after = next_cp, look = end;
        if (end < displayed.size()) U16_NEXT(displayed, look, static_cast<int32_t>(displayed.size()), after);
        const size_t byte_start = bytes.size();
        size_t cursor = first;
        while (cluster != turned.end() && cluster->end() <= end) {
          if (cluster->start() < cursor) { ++cluster; continue; }
          const size_t start = cluster->start();
          AppendText(run, displayed.substr(cursor, start - cursor), font, bytes, attrs, block, -1,
                     cells, small_cap_sources_, underlines, foreground_);
          glyph->text = displayed.substr(start, cluster->length());
          const size_t byte = bytes.size();
          object_text_[byte] = base::UTF16ToUTF8(glyph->text);
          bytes += "\xEF\xBF\xBC";
          display_only_.emplace_back(byte, 3);
          if (!cells.empty()) cells[byte] = {};
          Attribute(attrs, InlineTextAttribute(nullptr, base::span_from_ref(*glyph), block, layout, font,
                                               foreground_, available), byte, bytes.size());
          cursor = cluster->end();
          resets[bytes.size()] = offset + std::min(cursor, run.text.size());
          ++cluster;
        }
        AppendText(run, displayed.substr(cursor, end - cursor), font, bytes, attrs, block, after,
                   cells, small_cap_sources_, underlines, foreground_);
        if (char16_t emphasis_glyph = WordEmphasisGlyph(run); emphasis_glyph && bytes.size() > byte_start) {
          const int pixels = std::max(4, (run.size ? run.size : font.GetFontSize()) / 2);
          const auto& family = run.east_asian_family.empty() ? run.family : run.east_asian_family;
          auto mark_font = gfx::FontList({family.empty() ? font.GetFontName() : family}, gfx::Font::NORMAL,
                                         pixels, gfx::Font::Weight::NORMAL);
          emphasis_ranges.push_back({byte_start, bytes.size(), emphasis_glyph, run.emphasis == Run::Emphasis::kUnderDot,
                                     mark_font, run.rgb ? SK_ColorBLACK | *run.rgb : foreground_});
        }
        if (compress_leading || !marks.empty()) {
          base::i18n::UTF8CharIterator chars(std::string_view(bytes).substr(byte_start));
          while (!chars.end()) {
            const size_t pos = byte_start + chars.array_pos();
            const int32_t cp = chars.get();
            chars.Advance();
            if (compress_leading && WordCompressiblePunctuation(cp))
              leading_marks.emplace(pos, .5f * (run.size ? run.size : font.GetFontSize()));
            if (cp <= 0xffff && marks.contains(static_cast<char16_t>(cp)))
              hanging_marks.emplace_back(pos, byte_start + chars.array_pos());
          }
        }
        if (rtl && end == rtl_range->end()) {
          if (override_brackets) control("\xe2\x80\xac", end);  // PDF
          control("\xe2\x80\x8f", end);  // RLM
          ++rtl_range;
        }
        first = end;
      }
    };
    size_t consumed = 0;
    while (point != hyphens.end() && *point <= display_offset + displayed.size()) {
      const size_t split = *point++ - display_offset;
      append_span(consumed, split, 0xad);
      display_only_.emplace_back(bytes.size(), 2);
      AppendText(run, u"\u00ad", font, bytes, attrs, block, following[r], cells, small_cap_sources_, underlines, foreground_);
      resets[bytes.size()] = offset + std::min(split, run.text.size());
      consumed = split;
    }
    append_span(consumed, displayed.size(), following[r]);
    if (run.word_kinsoku || run.strict_japanese_breaks) {
      // Pango works in display bytes, which include inline objects, field results
      // and bidi controls that do not have a corresponding editable offset.
      base::i18n::UTF8CharIterator chars(std::string_view(bytes).substr(begin));
      while (!chars.end()) {
        const auto [before, after] = WordLineProhibitions(run, chars.get());
        if (before) prohibited_bytes.push_back(begin + chars.array_pos());
        chars.Advance();
        if (after) prohibited_bytes.push_back(begin + chars.array_pos());
      }
    }
    if (!displayed.empty()) {
      int32_t tail = displayed.size();
      U16_PREV(displayed, 0, tail, prior_character);
    }
    display_offset += displayed.size();
    if (run.character_border && bytes.size() > begin) {
      if (!borders.empty() && borders.back().end == int(begin) && *borders.back().border == *run.character_border)
        borders.back().end = bytes.size();
      else borders.emplace_back(int(begin), int(bytes.size()), run.character_border);
    }
    if ((run.text_gradient || run.text_line) && bytes.size() > begin)
      gradients_.push_back({static_cast<int>(begin), static_cast<int>(bytes.size()), run.text_gradient, run.text_line, run.outline_style});
    if (run.double_strike && bytes.size() > begin)
      double_strikes_.push_back({static_cast<int>(begin), static_cast<int>(bytes.size()),
          run.size ? run.size : font.GetFontSize(), run.rgb.value_or(block.ParagraphPaper() < 0x808080 ? 0xffffff : 0)});
    if (run.bookmark_link >= 0 && bytes.size() > begin) links_.push_back({begin, bytes.size(), run.bookmark_link});
    offset += run.text.size();
    if (field != metrics.field_values.end()) resets[bytes.size()] = offset;
    if (run.source_break && run.break_clear != Run::Clear::kNone && run.text == u"\n")
      clears.emplace(bytes.size(), run.break_clear);
    if (run.hard_page_break) page_breaks.push_back(bytes.size());
    if (run.column_break) column_breaks.push_back(bytes.size());
  }
  run_positions_.emplace_back(SIZE_MAX, bytes.size());
  TabLeaders leaders_by_byte;
  if (bytes.contains('\t')) {
    auto runs = block.runs;
    for (const auto& [r, value] : metrics.field_values)
      if (r < runs.size()) runs[r].text = value;
    size_t cursor = 0;
    TabLeaders leaders;
    font_size_ = font.GetFontSize();
    for (const auto& [tab_offset, advance] : WordTabWidths(block, runs, image_widths, &leaders)) {
      cursor = bytes.find('\t', cursor);
      if (cursor == bytes.npos) break;
      tab_bytes_.push_back(cursor);
      if (auto it = leaders.find(tab_offset); it != leaders.end()) leaders_by_byte.emplace(cursor, it->second);
      bytes[cursor] = ' ';
      PangoRectangle ink{}, logical{0, 0, base::ClampRound(advance * PANGO_SCALE), 0};
      Attribute(attrs, pango_attr_shape_new(&ink, &logical), cursor, cursor + 1);
      ++cursor;
    }
  }
  if (block.break_latin_words) {
    auto text = base::UTF8ToUTF16(bytes);
    const auto boundaries = libcr::DocumentLineBreaks(ParagraphBreakOptions(block, block.runs), text);
    base::i18n::UTF8CharIterator cursor(bytes);
    size_t utf16 = 0;
    for (const auto& boundary : boundaries) {
      const size_t start_byte = cursor.array_pos();
      while (utf16 < boundary.end && !cursor.end()) {
        utf16 += U16_LENGTH(cursor.get());
        cursor.Advance();
      }
      Attribute(attrs, pango_attr_allow_breaks_new(false), start_byte, cursor.array_pos());
    }
  }
  if (!prohibited_bytes.empty()) {
    base::i18n::UTF8CharIterator chars(bytes);
    size_t previous = 0;
    int32_t left = 0;
    for (size_t stop : prohibited_bytes) {
      while (!chars.end() && chars.array_pos() < stop) {
        previous = chars.array_pos();
        left = chars.get();
        chars.Advance();
      }
      if (!stop || chars.end() || left == '\n' || left == '\r' || left == 0x2028 || left == 0x2029) continue;
      Attribute(attrs, pango_attr_allow_breaks_new(false), previous, stop + U8_LENGTH(chars.get()));
    }
  }
  length_ = bytes.size();
  pango_layout_set_text(layout, bytes.data(), bytes.size());
  std::map<int, int> ink_starts;
  if (!cells.empty() || block.cell_fit_text) {
    pango_layout_set_width(layout, -1);
    pango_layout_set_attributes(layout, attrs);
    auto* spaced = pango_attr_list_copy(attrs);
    ApplyCellSpacing(layout, spaced, bytes, cells, ink_starts, block.cell_fit_text ? available : 0);
    pango_attr_list_unref(attrs);
    attrs = spaced;
    pango_layout_set_width(layout, wrap_width);
  }
  pango_layout_set_attributes(layout, attrs);
  if ((block.hyphen_zone > 0 || block.consecutive_hyphen_limit) && !hyphens.empty()) {
    unsigned consecutive = 0;
    pango_layout_set_justify(layout, false);
    // Keep the word on the following line when its preceding space falls in
    // the compatibility zone. Use shaped advances, including bidi runs.
    for (int i = 0; i < pango_layout_get_line_count(layout); ++i) {
      auto* line = pango_layout_get_line_readonly(layout, i);
      const int end = line->start_index + line->length;
      if (line->length < 2 || !std::ranges::binary_search(display_only_, std::pair<size_t, size_t>{size_t(end - 2), 2})) {
        consecutive = 0;
        continue;
      }
      const bool limit_reached = block.consecutive_hyphen_limit && consecutive >= block.consecutive_hyphen_limit;
      ++consecutive;
      int start = end;
      while (start > line->start_index) {
        int prev = start;
        UChar32 ch;
        // SAFETY: ICU bounds the backwards step by the current UTF-8 line start.
        UNSAFE_BUFFERS(U8_PREV(bytes.data(), line->start_index, prev, ch));
        if (!u_isalpha(ch) && !u_getCombiningClass(ch) && ch != 0xad) break;
        start = prev;
      }
      if (start == end || end == static_cast<int>(bytes.size())) continue;
      if (!limit_reached) {
        int* ranges = nullptr;
        int count = 0;
        int last_ink = start;
        while (last_ink > line->start_index && bytes[last_ink - 1] == ' ') --last_ink;
        if (last_ink == line->start_index) continue;
        pango_layout_line_get_x_ranges(line, line->start_index, last_ink, &ranges, &count);
        int advance = 0;
        // SAFETY: Pango returns two coordinates per range and transfers ownership.
        auto spans = UNSAFE_BUFFERS(base::span(ranges, static_cast<size_t>(2 * count)));
        for (size_t j = 0; j < spans.size(); j += 2) advance += std::abs(spans[j + 1] - spans[j]);
        g_free(ranges);
        const int indent = line->is_paragraph_start ? std::max(0, first_indent) : std::max(0, -first_indent);
        if (!block.hyphen_zone || available - indent - double(advance) / PANGO_SCALE > block.hyphen_zone) continue;
      }
      int after = end;
      if (limit_reached) {
        while (after < static_cast<int>(bytes.size())) {
          int character_end = after;
          UChar32 ch;
          // SAFETY: ICU bounds this UTF-8 step by the paragraph length.
          UNSAFE_BUFFERS(U8_NEXT(bytes.data(), character_end, static_cast<int>(bytes.size()), ch));
          if (!u_isalpha(ch) && !u_getCombiningClass(ch) && ch != 0xad) break;
          after = character_end;
        }
      } else ++after;
      while (after < static_cast<int>(bytes.size()) && U8_IS_TRAIL(bytes[after])) ++after;
      auto* updated = pango_attr_list_copy(attrs);
      Attribute(updated, pango_attr_allow_breaks_new(false), start, after);
      consecutive = 0;
      pango_layout_set_attributes(layout, updated);
      pango_attr_list_unref(attrs);
      attrs = updated;
    }
    pango_layout_set_justify(layout, alignment == "justified");
  }
  if (!leading_marks.empty() && !block.cell_fit_text) {
    auto* base_attrs = pango_attr_list_ref(attrs);
    auto base_ink = ink_starts;
    std::vector<int> previous;
    for (int pass = 0; pass < 8; ++pass) {
      std::vector<int> starts;
      for (auto* lines = pango_layout_get_lines_readonly(layout); lines; lines = lines->next) {
        const int pos = static_cast<const PangoLayoutLine*>(lines->data)->start_index;
        if (leading_marks.contains(pos)) starts.push_back(pos);
      }
      if (starts == previous) break;
      previous = starts;
      std::map<size_t, CellSpacing> selected;
      for (int pos : starts) {
        auto it = cells.upper_bound(pos);
        if (it != cells.begin() && std::prev(it)->second.mode != CellSpacing::kNone) continue;
        selected[pos] = {CellSpacing::kTrimSideBearings, leading_marks.at(pos)};
        selected.try_emplace(pos + 1, CellSpacing{});
      }
      pango_layout_set_attributes(layout, base_attrs);
      auto* updated = pango_attr_list_copy(base_attrs);
      ink_starts = base_ink;
      ApplyCellSpacing(layout, updated, bytes, selected, ink_starts, 0);
      pango_layout_set_attributes(layout, updated);
      pango_attr_list_unref(attrs);
      attrs = updated;
    }
    pango_attr_list_unref(base_attrs);
  }
  if (!hanging_marks.empty() && wrap_width > 0) {
    int boundary_count = 0;
    auto* log_attrs = pango_layout_get_log_attrs_readonly(layout, &boundary_count);
    auto breaks = UNSAFE_BUFFERS(base::span(log_attrs, static_cast<size_t>(boundary_count)));
    base::i18n::UTF8CharIterator cursor(bytes);
    size_t character = 0;
    std::erase_if(hanging_marks, [&](const auto& mark) {
      while (!cursor.end() && cursor.array_pos() < static_cast<size_t>(mark.second)) {
        cursor.Advance();
        ++character;
      }
      return character >= breaks.size() || !breaks[character].is_line_break;
    });
    pango_layout_set_justify(layout, false);
    // Measure the actual shaped prefix (including ruby and inline objects).
    // Join the last punctuation to this line only if its prefix already fits.
    auto advance = [](PangoLayoutLine* line, int end) {
      int* pairs = nullptr;
      int count = 0;
      pango_layout_line_get_x_ranges(line, line->start_index, end, &pairs, &count);
      auto ranges = UNSAFE_BUFFERS(base::span(pairs, static_cast<size_t>(count) * 2));
      int64_t width = 0;
      for (size_t j = 0; j < ranges.size(); j += 2) width += std::abs(ranges[j + 1] - ranges[j]);
      g_free(pairs);
      return width;
    };
    for (int i = 0; i + 1 < pango_layout_get_line_count(layout); ++i) {
      auto* line = pango_layout_get_line_readonly(layout, i);
      auto* next_line = pango_layout_get_line_readonly(layout, i + 1);
      if (!line->length || next_line->is_paragraph_start || next_line->start_index != line->start_index + line->length ||
          std::string_view(bytes).substr(line->start_index, line->length).ends_with("\xe2\x80\xa8")) continue;
      const int begin = next_line->start_index, end = begin + next_line->length;
      auto mark = std::ranges::lower_bound(hanging_marks, begin, {}, &std::pair<int, int>::first);
      if (mark == hanging_marks.end() || mark->first >= end) continue;
      PangoRectangle logical;
      pango_layout_line_get_extents(line, nullptr, &logical);
      const int indent = line->is_paragraph_start ? std::max(0, first_indent) : std::max(0, -first_indent);
      const int64_t remaining = wrap_width - int64_t{indent} * PANGO_SCALE - logical.width;
      if (remaining < 0) continue;
      for (; mark != hanging_marks.end() && mark->first < end; ++mark) {
        if (mark->first != begin && advance(next_line, mark->first) > remaining) break;
        if (advance(next_line, mark->second) <= remaining) continue;
        auto* updated = pango_attr_list_copy(attrs);
        Attribute(updated, pango_attr_allow_breaks_new(false), line->start_index, mark->second);
        pango_layout_set_attributes(layout, updated);
        pango_attr_list_unref(attrs);
        attrs = updated;
        break;
      }
    }
    pango_layout_set_justify(layout, alignment == "justified");
  }
  auto underline_end = [&](PangoLayoutLine* line) {
    const int begin = line->start_index;
    int end = begin + line->length;
    if (block.trim_underlined_spaces) {
      if (end - begin >= 3 && std::string_view(bytes).substr(end - 3, 3) == "\xe2\x80\xa8") end -= 3;
      while (end > begin) {
        if (bytes[end - 1] == ' ' && !std::ranges::binary_search(tab_bytes_, end - 1)) { --end; continue; }
        if (end - begin >= 3 && std::ranges::binary_search(display_only_, std::pair<size_t, size_t>{size_t(end - 3), 3})) {
          auto tag = std::string_view(bytes).substr(end - 3, 3);
          if (tag == "\xe2\x80\xae" || tag == "\xe2\x80\xac" || tag == "\xe2\x80\x8f") { end -= 3; continue; }
        }
        break;
      }
    }
    return end;
  };
  if (block.trim_underlined_spaces && bytes.contains(' ') &&
      std::ranges::any_of(block.runs, [](const Run& run) { return run.underline != Run::Underline::kNone; })) {
    PangoAttrList* trimmed = nullptr;
    for (auto* item = pango_layout_get_lines_readonly(layout); item; item = item->next) {
      auto* line = static_cast<PangoLayoutLine*>(item->data);
      int begin = underline_end(line), end = line->start_index + line->length;
      if (begin == end) continue;
      if (!trimmed) trimmed = pango_attr_list_copy(attrs);
      auto* attr = pango_attr_underline_new(PANGO_UNDERLINE_NONE);
      attr->start_index = begin;
      attr->end_index = end;
      pango_attr_list_change(trimmed, attr);
    }
    if (trimmed) {
      pango_layout_set_attributes(layout, trimmed);
      pango_attr_list_unref(trimmed);
    }
  }
  pango_attr_list_unref(attrs);

  using Align = ParagraphFormat::TextAlignment;
  std::map<int, std::pair<int, int>> run_shifts;  // UTF-8 start -> (end, rise in Pango units).
  if (block.text_alignment == Align::kTop || block.text_alignment == Align::kCenter ||
      block.text_alignment == Align::kBottom) {
    auto* runs = pango_layout_get_iter(layout);
    do {
      auto* run = pango_layout_iter_get_run_readonly(runs);
      if (!run) continue;
      PangoRectangle box, line;
      pango_layout_iter_get_run_extents(runs, nullptr, &box);
      pango_layout_iter_get_line_extents(runs, nullptr, &line);
      const int top = box.y - line.y;
      const int bottom = top + box.height - line.height;
      const int rise = block.text_alignment == Align::kTop ? top :
                       block.text_alignment == Align::kBottom ? bottom : (top + bottom) / 2;
      if (rise) run_shifts.emplace(run->item->offset, std::pair{run->item->offset + run->item->length, rise});
    } while (pango_layout_iter_next_run(runs));
    pango_layout_iter_free(runs);
    if (!run_shifts.empty()) {
      auto* current = pango_layout_get_attributes(layout);
      auto* aligned = pango_attr_list_copy(current);
      auto* styles = pango_attr_list_get_iterator(current);
      for (const auto& [start, shift] : run_shifts) {
        int begin, end;
        pango_attr_iterator_range(styles, &begin, &end);
        while (end <= start && pango_attr_iterator_next(styles))
          pango_attr_iterator_range(styles, &begin, &end);
        auto* existing = reinterpret_cast<PangoAttrInt*>(pango_attr_iterator_get(styles, PANGO_ATTR_RISE));
        auto* attr = pango_attr_rise_new(shift.second + (existing ? existing->value : 0));
        attr->start_index = start;
        attr->end_index = shift.first;
        pango_attr_list_change(aligned, attr);
      }
      pango_attr_iterator_destroy(styles);
      pango_layout_set_attributes(layout, aligned);
      pango_attr_list_unref(aligned);
    }
  }
  auto shift_at = [&](int byte) {
    auto it = run_shifts.upper_bound(byte);
    if (it == run_shifts.begin()) return 0;
    const auto& [end, rise] = std::prev(it)->second;
    return byte < end ? PANGO_PIXELS(rise) : 0;
  };

  // Pango splits letter spacing on both sides. Remove each punctuation mark's
  // actual left and right bearings without shifting its ink into the next cell.
  if (!ink_starts.empty()) {
    auto* runs = pango_layout_get_iter(layout);
    do {
      auto* run = pango_layout_iter_get_run(runs);
      if (!run) continue;
      PangoGlyphItemIter cluster;
      for (auto ok = pango_glyph_item_iter_init_start(&cluster, run, bytes.data()); ok;
           ok = pango_glyph_item_iter_next_cluster(&cluster)) {
        auto pos = ink_starts.find(cluster.start_index);
        if (pos == ink_starts.end()) continue;
        int first = std::min(cluster.start_glyph, cluster.end_glyph), last = std::max(cluster.start_glyph, cluster.end_glyph);
        if (cluster.end_glyph < cluster.start_glyph) { ++first; ++last; }
        PangoRectangle ink;
        pango_glyph_string_extents_range(run->glyphs, first, last, run->item->analysis.font, &ink, nullptr);
        // SAFETY: PangoGlyphString owns num_glyphs entries. The cluster iterator
        // refers to glyphs within this same string in visual order.
        auto glyphs = UNSAFE_BUFFERS(base::span(run->glyphs->glyphs, static_cast<size_t>(run->glyphs->num_glyphs)));
        for (auto& glyph : glyphs.subspan(static_cast<size_t>(first), static_cast<size_t>(last - first))) glyph.geometry.x_offset += pos->second - ink.x;
      }
    } while (pango_layout_iter_next_run(runs));
    pango_layout_iter_free(runs);
  }

  // Pango's cursor boundaries keep a combining sequence together across runs.
  std::vector<std::pair<int, size_t>> mark_positions;
  if (!emphasis_ranges.empty()) {
    int count = 0;
    auto* data = pango_layout_get_log_attrs_readonly(layout, &count);
    auto boundaries = UNSAFE_BUFFERS(base::span(data, static_cast<size_t>(count)));
    base::i18n::UTF8CharIterator cursor(bytes);
    size_t index = 0, range = 0;
    while (!cursor.end() && range < emphasis_ranges.size()) {
      const size_t at = cursor.array_pos();
      if (at >= emphasis_ranges[range].end) { ++range; continue; }
      if (at >= emphasis_ranges[range].begin && index < boundaries.size() && boundaries[index].is_cursor_position &&
          !u_isUWhiteSpace(cursor.get()) && !u_iscntrl(cursor.get()))
        mark_positions.emplace_back(at, range);
      cursor.Advance();
      ++index;
    }
  }
  auto mark = mark_positions.begin();
  auto* iter = pango_layout_get_iter(layout);
  int y = insets.top();
  size_t image = 0, pos = 0, character = 0;
  auto reset = resets.begin();
  if (reset != resets.end() && reset->first == 0) {
    character = reset->second;
    ++reset;
  }
  do {
    auto* line = pango_layout_iter_get_line_readonly(iter);
    if (line->start_index == static_cast<int>(bytes.size()) &&
        ((!block.split_page_break_mark && !page_breaks.empty() && page_breaks.back() == line->start_index) ||
         (!column_breaks.empty() && column_breaks.back() == line->start_index))) break;
    while (pos < static_cast<size_t>(line->start_index)) {
      unsigned char c = bytes[pos++];
      if ((c & 0xc0) != 0x80) character += c >= 0xf0 ? 2 : 1;
      if (reset != resets.end() && reset->first == pos) { character = reset->second; ++reset; }
    }
    PangoRectangle rect;
    pango_layout_iter_get_line_extents(iter, nullptr, &rect);
    int h = std::max(1, PANGO_PIXELS_CEIL(rect.height));
    int ascent = PANGO_PIXELS(pango_layout_iter_get_baseline(iter) - rect.y);
    auto span = std::ranges::upper_bound(underlines, line->start_index, {}, &UnderlineSpan::end);
    if (block.space_for_underline && block.text_alignment != ParagraphFormat::TextAlignment::kBaseline) {
      for (auto* node = line->runs; node && span != underlines.end() && span->begin < line->start_index + line->length; node = node->next) {
        auto* glyphs = static_cast<PangoGlyphItem*>(node->data);
        const int begin = glyphs->item->offset, end = begin + glyphs->item->length;
        auto it = std::lower_bound(span, underlines.end(), begin,
                                   [](const UnderlineSpan& item, int position) { return item.end <= position; });
        for (; it != underlines.end() && it->begin < end; ++it) {
          if (!it->extra_descent) continue;
          PangoRectangle logical;
          pango_glyph_string_extents(glyphs->glyphs, glyphs->item->analysis.font, nullptr, &logical);
          h = std::max(h, ascent - it->rise - shift_at(begin) + base::ClampCeil(
              (logical.y + logical.height) / double(PANGO_SCALE) + it->extra_descent));
        }
      }
    }
    int above_marks = 0, below_marks = 0;
    const auto first_mark = mark;
    while (mark != mark_positions.end() && mark->first < line->start_index + line->length) {
      const auto& info = emphasis_ranges[mark->second];
      auto& room = info.below ? below_marks : above_marks;
      room = std::max(room, info.font.GetHeight());
      ++mark;
    }
    ascent += above_marks;
    h += above_marks + below_marks;
    if (block.line >= 0) {
      const int fixed = std::max(1, base::ClampRound(block.line / 15.));
      int requested = block.line_rule == ParagraphFormat::LineRule::kAuto ?
          std::max(1, base::ClampRound(h * block.line / 240.)) :
          block.line_rule == ParagraphFormat::LineRule::kExact ? fixed : std::max(fixed, h);
      ascent += (requested - h) / 2;
      h = requested;
    }
    if (block.snap_lines && block.word_grid.line_pitch > 0 && block.line_rule != ParagraphFormat::LineRule::kExact) {
      float pitch = block.word_grid.line_pitch;
      int grid_height = base::ClampRound(std::ceil(h / pitch) * pitch);
      ascent += (grid_height - h) / 2;
      h = grid_height;
    }
    metrics.text_width = std::max(metrics.text_width, PANGO_PIXELS_CEIL(rect.width));
    const int x = insets.left() + PANGO_PIXELS(rect.x);
    if (block.shape_horizontal_overflow.value_or(false) || !hanging_marks.empty()) {
      metrics.overflow_left = std::max(metrics.overflow_left, -x);
      metrics.overflow_right = std::max(metrics.overflow_right, x + PANGO_PIXELS_CEIL(rect.width) - width);
    }
    const int baseline = base::ClampAdd(y, ascent);
    const int bottom = base::ClampAdd(y, h);
    lines_.push_back({y, bottom, x, baseline, line});
    for (auto it = first_mark; it != mark; ++it) {
      const auto& info = emphasis_ranges[it->second];
      int left, right;
      pango_layout_line_index_to_x(line, it->first, false, &left);
      pango_layout_line_index_to_x(line, it->first, true, &right);
      const int w = std::max(info.font.GetFontSize(), PANGO_PIXELS(std::abs(right - left)));
      const int center = x + PANGO_PIXELS((int64_t{left} + right) / 2);
      emphasis_.push_back({{center - w / 2, info.below ? bottom - info.font.GetHeight() : y, w, info.font.GetHeight()},
                           info.glyph, info.font, info.color});
    }
    int end = line->start_index + line->length;
    for (auto it = std::ranges::upper_bound(borders, line->start_index, {}, &TextBorder::end);
         it != borders.end() && it->begin < end; ++it) {
      int* ranges;
      int count;
      pango_layout_line_get_x_ranges(line, std::max(line->start_index, it->begin), std::min(end, it->end), &ranges, &count);
      auto edges = UNSAFE_BUFFERS(base::span(ranges, static_cast<size_t>(count) * 2));
      gfx::Rect merged;
      for (size_t j = 0; j < edges.size(); j += 2) {
        int l = left_inset_ + PANGO_PIXELS(edges[j]), r = left_inset_ + PANGO_PIXELS(edges[j + 1]);
        if (!merged.IsEmpty() && l > merged.right()) { character_borders_.emplace_back(merged, it->border); merged = {}; }
        merged.Union(gfx::Rect(l, y, r-l, h));
      }
      if (!merged.IsEmpty()) character_borders_.emplace_back(merged, it->border);
      g_free(ranges);
    }
    const int decoration_end = underline_end(line);
    for (; span != underlines.end() && span->begin < decoration_end; ++span) {
      int* ranges;
      int count;
      pango_layout_line_get_x_ranges(line, std::max(line->start_index, span->begin), std::min(decoration_end, span->end), &ranges, &count);
      auto edges = UNSAFE_BUFFERS(base::span(ranges, static_cast<size_t>(count) * 2));
      const int bottom_edge = baseline - shift_at(std::max(line->start_index, span->begin)) - span->rise + base::ClampRound(span->extra_descent) + std::max(2, span->pixels / 5);
      for (size_t i = 0; i < edges.size(); i += 2) {
        const int left = PANGO_PIXELS(edges[i]), right = PANGO_PIXELS(edges[i + 1]);
        underlines_.push_back({{left_inset_ + left, bottom_edge - span->pixels, right - left, span->pixels},
                               span->pattern, span->heavy, span->color});
        if (span->double_line) {
          auto second = underlines_.back();
          second.bounds.Offset(0, -2 * std::max(1, span->pixels / 16));
          underlines_.push_back(second);
        }
      }
      g_free(ranges);
    }
    for (auto it = leaders_by_byte.lower_bound(line->start_index); it != leaders_by_byte.end() && it->first < size_t(end); ++it) {
      int a, b;
      pango_layout_line_index_to_x(line, it->first, false, &a);
      pango_layout_line_index_to_x(line, it->first, true, &b);
      leaders_.push_back({it->second, x + PANGO_PIXELS(std::min(a, b)), x + PANGO_PIXELS(std::max(a, b)), baseline});
    }
    while (image < images_.size() && images_[image] < end) {
      int leading, trailing;
      pango_layout_line_index_to_x(line, images_[image], false, &leading);
      pango_layout_line_index_to_x(line, images_[image], true, &trailing);
      const auto& object = block.pictures[image];
      auto& picture = metrics.picture_bounds[image++];
      picture.Offset(x + PANGO_PIXELS(std::min(leading, trailing)), baseline - shift_at(images_[image - 1]) - picture.height());
      if (auto breaks = math_breaks.find(image - 1); breaks != math_breaks.end() && line->length == 3) {
        for (int row_bottom : breaks->second) {
          const int boundary = picture.y() + row_bottom;
          if (boundary > y && boundary < bottom && (metrics.lines.empty() || boundary > metrics.lines.back().bottom))
            metrics.lines.push_back({boundary, character, false});
        }
      }
      if (!object.effect_extent.IsEmpty()) {
        const auto& e = object.effect_extent;
        const double sx = double(picture.width()) / (object.size.width() + e.width());
        const double sy = double(picture.height()) / (object.size.height() + e.height());
        picture.Inset(gfx::Insets::TLBR(base::ClampRound(e.top() * sy), base::ClampRound(e.left() * sx),
            base::ClampRound(e.bottom() * sy), base::ClampRound(e.right() * sx)));
      }
    }
    const bool hard = end < static_cast<int>(bytes.size()) && bytes[end] == '\n' &&
                      std::ranges::binary_search(page_breaks, end + 1);
    const bool column = end < static_cast<int>(bytes.size()) && bytes[end] == '\n' &&
                        std::ranges::binary_search(column_breaks, end + 1);
    auto restart = clears.find(end + 1);
    metrics.lines.push_back({bottom, character, hard, column,
        restart == clears.end() ? Run::Clear::kNone : restart->second});
    y = bottom;
  } while (pango_layout_iter_next_line(iter));
  pango_layout_iter_free(iter);
  if (metrics.lines.empty()) metrics.lines.push_back({y, 0, false});
  metrics.lines.back().bottom = base::ClampAdd(y, insets.bottom());
}

WordInlineLayout::~WordInlineLayout() = default;

gfx::Range WordInlineLayout::RunBytes(size_t first, size_t end) const {
  auto byte = [&](size_t run) {
    return std::ranges::lower_bound(run_positions_, run, {}, &std::pair<size_t, size_t>::first)->second;
  };
  return {byte(first), byte(end)};
}

std::vector<gfx::Rect> WordInlineLayout::RangeBounds(gfx::Range bytes) const {
  std::vector<gfx::Rect> result;
  for (const auto& line : lines_) {
    const int begin = std::max<int>(bytes.start(), line.shaped->start_index);
    const int end = std::min<int>(bytes.end(), line.shaped->start_index + line.shaped->length);
    if (begin > end) continue;
    if (begin == end) {
      if (!bytes.is_empty()) continue;
      int x;
      pango_layout_line_index_to_x(line.shaped, begin, false, &x);
      result.emplace_back(line.x + PANGO_PIXELS(x), line.top, 1, line.bottom - line.top);
      break;
    }
    int* ranges = nullptr;
    int count = 0;
    pango_layout_line_get_x_ranges(line.shaped, begin, end, &ranges, &count);
    // SAFETY: Pango returns two coordinates per range.
    auto edges = UNSAFE_BUFFERS(base::span(ranges, static_cast<size_t>(count) * 2));
    for (size_t i = 0; i < edges.size(); i += 2) {
      const int left = PANGO_PIXELS(edges[i]);
      result.emplace_back(left_inset_ + left, line.top, std::max(1, PANGO_PIXELS(edges[i + 1]) - left),
                          line.bottom - line.top);
    }
    g_free(ranges);
  }
  return result;
}

size_t WordInlineLayout::CaretAt(gfx::Point point) const {
  if (lines_.empty()) return 0;
  auto row = std::ranges::upper_bound(lines_, point.y(), {}, &Line::bottom);
  if (row == lines_.end()) row = std::prev(row);
  int index, trailing;
  pango_layout_line_x_to_index(row->shaped, (point.x() - row->x) * PANGO_SCALE, &index, &trailing);
  std::string_view text(pango_layout_get_text(layout_.get()), length_);
  return g_utf8_offset_to_pointer(text.substr(index).data(), trailing) - text.data();
}

int WordInlineLayout::LinkAt(gfx::Point point) const {
  if (links_.empty()) return -1;
  auto row = std::ranges::upper_bound(lines_, point.y(), {}, &Line::bottom);
  if (row == lines_.end() || point.y() < row->top) return -1;
  int index, trailing;
  if (!pango_layout_line_x_to_index(row->shaped, (point.x() - row->x) * PANGO_SCALE, &index, &trailing)) return -1;
  auto link = std::ranges::upper_bound(links_, static_cast<size_t>(index), {}, &Link::end);
  return link != links_.end() && link->begin <= static_cast<size_t>(index) ? link->target : -1;
}

std::u16string WordInlineLayout::SelectedText(gfx::Range range) const {
  std::string_view text(pango_layout_get_text(layout_.get()), length_);
  size_t start = range.GetMin(), end = std::min(range.GetMax(), length_);
  if (start >= end) return {};
  std::string restored;
  if (!tab_bytes_.empty()) {
    restored.assign(text.substr(start, end - start));
    for (auto it = std::ranges::lower_bound(tab_bytes_, start); it != tab_bytes_.end() && *it < end; ++it)
      restored[*it - start] = '\t';
  }
  const auto source = restored.empty() ? text.substr(start, end - start) : std::string_view(restored);
  const size_t origin = start;
  std::string result;
  auto cap = std::ranges::lower_bound(small_cap_sources_, start, {}, &std::pair<size_t, int32_t>::first);
  auto append_to = [&](size_t end_byte) {
    while (cap != small_cap_sources_.end() && cap->first < end_byte) {
      result.append(source.substr(start - origin, cap->first - start));
      char encoded[6];
      result.append(encoded, g_unichar_to_utf8(cap->second, encoded));
      start = cap->first + U8_LENGTH(cap->second == 0x5c ? 0xa5 : u_toupper(cap->second));
      ++cap;
    }
    result.append(source.substr(start - origin, end_byte - start));
  };
  for (auto it = std::ranges::lower_bound(display_only_, start, {}, &std::pair<size_t, size_t>::first);
       it != display_only_.end() && it->first < end; ++it) {
    append_to(it->first);
    if (auto object = object_text_.find(it->first); object != object_text_.end()) result += object->second;
    start = std::min(end, it->first + it->second);
  }
  append_to(end);
  return base::UTF8ToUTF16(result);
}

void WordInlineLayout::Paint(gfx::Canvas* canvas, gfx::Rect clip, gfx::Range selection, SkColor selection_color) const {
  if (clip.IsEmpty()) return;
  const double scale = std::clamp<double>(canvas->image_scale(), 1, 4);
  // Only rasterize the visible page fragment, in bounded transparent tiles.
  for (int y = clip.y(); y < clip.bottom(); y += 512) {
    for (int x = clip.x(); x < clip.right(); x += 512) {
      const int w = std::min(512, clip.right() - x), h = std::min(512, clip.bottom() - y);
      SkBitmap bitmap;
      if (!bitmap.tryAllocN32Pixels(base::ClampCeil(w * scale), base::ClampCeil(h * scale))) return;
      bitmap.eraseColor(SK_ColorTRANSPARENT);
      auto* surface = cairo_image_surface_create_for_data(static_cast<unsigned char*>(bitmap.getPixels()),
          CAIRO_FORMAT_ARGB32, bitmap.width(), bitmap.height(), bitmap.rowBytes());
      auto* cr = cairo_create(surface);
      cairo_scale(cr, double(bitmap.width()) / w, double(bitmap.height()) / h);
      cairo_translate(cr, -x, -y);
      cairo_set_source_rgb(cr, SkColorGetR(foreground_) / 255., SkColorGetG(foreground_) / 255., SkColorGetB(foreground_) / 255.);
      auto line = std::ranges::upper_bound(lines_, y, {}, &Line::bottom);
      for (; line != lines_.end() && line->top < y + h; ++line) {
        if (!selection.is_empty()) {
          const int start = std::max<int>(selection.GetMin(), line->shaped->start_index);
          const int end = std::min<int>(selection.GetMax(), line->shaped->start_index + line->shaped->length);
          if (start < end) {
            int* ranges;
            int count;
            pango_layout_line_get_x_ranges(line->shaped, start, end, &ranges, &count);
            cairo_save(cr);
            cairo_set_source_rgba(cr, SkColorGetR(selection_color) / 255., SkColorGetG(selection_color) / 255.,
                                  SkColorGetB(selection_color) / 255., SkColorGetA(selection_color) / 255.);
            // SAFETY: Pango allocates two x coordinates per returned range.
            auto edges = UNSAFE_BUFFERS(base::span(ranges, static_cast<size_t>(count) * 2));
            for (size_t i = 0; i < edges.size(); i += 2) {
              const int left = edges[i], right = edges[i + 1];
              cairo_rectangle(cr, left_inset_ + double(left) / PANGO_SCALE, line->top,
                              double(right - left) / PANGO_SCALE, line->bottom - line->top);
            }
            cairo_fill(cr);
            cairo_restore(cr);
            g_free(ranges);
          }
        }
        cairo_move_to(cr, line->x, line->baseline);
        pango_cairo_show_layout_line(cr, line->shaped);
        const int first = line->shaped->start_index, last = first + line->shaped->length;
        auto grad = std::ranges::upper_bound(gradients_, first, {}, &GradientSpan::end);
        for (; grad != gradients_.end() && grad->begin < last; ++grad) {
          int* ranges;
          int count;
          pango_layout_line_get_x_ranges(line->shaped, std::max(first, grad->begin), std::min(last, grad->end),
                                         &ranges, &count);
          auto edges = UNSAFE_BUFFERS(base::span(ranges, static_cast<size_t>(count) * 2));
          cairo_save(cr);
          gfx::Rect bounds;
          for (size_t i = 0; i < edges.size(); i += 2) {
            const double left = left_inset_ + double(edges[i]) / PANGO_SCALE;
            const double right = left_inset_ + double(edges[i + 1]) / PANGO_SCALE;
            cairo_rectangle(cr, left, line->top, right - left, line->bottom - line->top);
            bounds.Union(gfx::Rect(base::ClampFloor(left), line->top, base::ClampCeil(right) - base::ClampFloor(left),
                                   line->bottom - line->top));
          }
          cairo_clip(cr);
          g_free(ranges);
          auto glyph_path = [&] {
            cairo_move_to(cr, line->x, line->baseline);
            pango_cairo_layout_line_path(cr, line->shaped);
          };
          auto gradient_path = [&](const SlideGradient& gradient, bool stroke) {
            if (!bounds.Intersects(gfx::Rect(x, y, w, h))) return;
            gfx::Canvas tile(gfx::Size(w, h), scale, false);
            auto area = bounds;
            area.Offset(-x, -y);
            PaintDrawingGradient(tile, area, gradient);
            auto pixels = tile.GetBitmap();
            auto* source = cairo_image_surface_create_for_data(static_cast<unsigned char*>(pixels.getPixels()),
                CAIRO_FORMAT_ARGB32, pixels.width(), pixels.height(), pixels.rowBytes());
            cairo_surface_set_device_scale(source, scale, scale);
            cairo_set_source_surface(cr, source, x, y);
            glyph_path();
            if (stroke) cairo_stroke(cr);
            else cairo_fill(cr);
            cairo_set_source_rgb(cr, 0, 0, 0);
            cairo_surface_destroy(source);
          };
          if (grad->outline && grad->outline->second > 0) {
            auto [ink, width] = *grad->outline;
            cairo_set_line_width(cr, width);
            cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
            if (grad->outline_style) {
              const auto& dash = grad->outline_style->dash;
              using Join = DrawingLinePattern::Join;
              cairo_set_line_join(cr, dash.join == Join::kRound ? CAIRO_LINE_JOIN_ROUND :
                                  dash.join == Join::kMiter ? CAIRO_LINE_JOIN_MITER : CAIRO_LINE_JOIN_BEVEL);
              if (dash.join == Join::kMiter) cairo_set_miter_limit(cr, dash.miter);
              const auto intervals = dash.ScaledIntervals(width);
              std::vector<double> lengths(intervals.begin(), intervals.end());
              cairo_set_dash(cr, lengths.data(), lengths.size(), 0);
            }
            if (grad->outline_style && grad->outline_style->gradient) gradient_path(*grad->outline_style->gradient, true);
            else {
              cairo_set_source_rgba(cr, SkColorGetR(ink)/255., SkColorGetG(ink)/255.,
                                    SkColorGetB(ink)/255., SkColorGetA(ink)/255.);
              glyph_path();
              cairo_stroke(cr);
            }
          }
          if (grad->fill) gradient_path(*grad->fill, false);
          cairo_restore(cr);
        }
        auto span = std::ranges::upper_bound(double_strikes_, first, {}, &StrikeSpan::end);
        for (; span != double_strikes_.end() && span->begin < last; ++span) {
          int* ranges;
          int count;
          pango_layout_line_get_x_ranges(line->shaped, std::max(first, span->begin), std::min(last, span->end),
                                         &ranges, &count);
          auto edges = UNSAFE_BUFFERS(base::span(ranges, static_cast<size_t>(count) * 2));
          const int thickness = std::max(1, span->size / 18);
          cairo_save(cr);
          cairo_set_source_rgb(cr, ((span->rgb >> 16) & 255) / 255., ((span->rgb >> 8) & 255) / 255., (span->rgb & 255) / 255.);
          for (size_t i = 0; i < edges.size(); i += 2)
            for (int delta : {-thickness, thickness})
              cairo_rectangle(cr, left_inset_ + double(edges[i]) / PANGO_SCALE, line->baseline - span->size / 3 + delta,
                              double(edges[i + 1] - edges[i]) / PANGO_SCALE, thickness);
          cairo_fill(cr);
          cairo_restore(cr);
          g_free(ranges);
        }
      }
      cairo_destroy(cr);
      cairo_surface_flush(surface);
      cairo_surface_destroy(surface);
      bitmap.setImmutable();
      canvas->DrawImageInt(gfx::ImageSkia::CreateFrom1xBitmap(bitmap), 0, 0, bitmap.width(), bitmap.height(),
                           x, y, w, h, true);
    }
  }
  canvas->Save();
  canvas->ClipRect(clip);
  for (const auto& item : emphasis_)
    if (clip.Intersects(item.bounds))
      canvas->DrawStringRectWithFlags(std::u16string(1, item.glyph), item.font, item.color, item.bounds,
                                      gfx::Canvas::NO_ELLIPSIS | gfx::Canvas::TEXT_ALIGN_CENTER);
  for (const auto& [box, border] : character_borders_) PaintCharacterBorder(*canvas, box, *border);
  for (const auto& line : underlines_)
    if (clip.Intersects(line.bounds)) DrawUnderlinePattern(*canvas, line.bounds, line.pattern, line.heavy, line.color);
  for (const auto& span : leaders_)
    if (span.baseline >= clip.y() - font_size_ && span.baseline <= clip.bottom() + font_size_)
      DrawWordTabLeader(*canvas, span.leader, span.left, span.right, span.baseline, font_size_, foreground_);
  canvas->Restore();
}
}  // namespace croffice
