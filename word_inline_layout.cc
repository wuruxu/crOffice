#include "crOffice/word_layout.h"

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

void AppendText(const Run& run, std::u16string_view text, const gfx::Font& fallback,
                std::string& bytes, PangoAttrList* attrs, const Block& block, int32_t following,
                std::map<size_t, CellSpacing>& cells, std::vector<std::pair<size_t, int32_t>>& sources) {
  bool small_cap = false;
  auto append = [&](size_t begin, size_t end, const std::string& family, bool complex, bool underline) {
    const size_t first = bytes.size();
    if (!small_cap && !run.all_caps) {
      bytes += base::UTF16ToUTF8(text.substr(begin, end - begin));
    } else {
      for (int32_t pos = begin; pos < static_cast<int32_t>(end);) {
        UChar32 cp;
        U16_NEXT(text, pos, static_cast<int32_t>(end), cp);
        const auto upper = u_toupper(cp);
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
    if ((half_points ? half_points * 50 : pixels * 75) < run.kerning_threshold)
      Attribute(attrs, pango_attr_font_features_new("kern=0"), first, bytes.size());
    if (small_cap) pixels = std::max(1, pixels - 3);
    const bool raised = run.endnote_mark || run.footnote_mark || run.baseline == Run::Baseline::kSuperscript;
    const bool lowered = !raised && run.baseline == Run::Baseline::kSubscript;
    const double rise = run.word_position * (2. / 3) + pixels * (raised ? .35 : lowered ? -.2 : 0.);
    if (rise) Attribute(attrs, pango_attr_rise_new(base::ClampRound(rise * PANGO_SCALE)), first, bytes.size());
    pango_font_description_set_absolute_size(font.get(), pixels * (raised || lowered ? .66 : 1.) * PANGO_SCALE);
    pango_font_description_set_weight(font.get(), (complex ? run.complex_bold : run.bold) ? PANGO_WEIGHT_BOLD : PANGO_WEIGHT_NORMAL);
    pango_font_description_set_style(font.get(), (complex ? run.complex_italic : run.italic) ? PANGO_STYLE_ITALIC : PANGO_STYLE_NORMAL);
    Attribute(attrs, pango_attr_font_desc_new(font.get()), first, bytes.size());
    if (underline) Attribute(attrs, pango_attr_underline_new(run.underline == Run::Underline::kDouble ?
        PANGO_UNDERLINE_DOUBLE : PANGO_UNDERLINE_SINGLE), first, bytes.size());
    if (run.strike) Attribute(attrs, pango_attr_strikethrough_new(true), first, bytes.size());
    if (run.highlight || run.form_shading) {
      const auto rgb = run.highlight.value_or(Run::kFormShadeRGB);
      Attribute(attrs, pango_attr_background_new(257 * ((rgb >> 16) & 255), 257 * ((rgb >> 8) & 255),
                                                257 * (rgb & 255)), first, bytes.size());
    }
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
    if (lower != small_cap || family != name || complex != cs || underlined != underline || next_fit != fit) {
      if (family) append(begin, next, *family, complex, underline);
      small_cap = lower;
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
// Measure natural Pango clusters before line breaking so inline objects keep
// their own width and fallback fonts contribute their actual advances.
void ApplyCellSpacing(PangoLayout* layout, PangoAttrList* attrs, const std::string& bytes,
                      const std::map<size_t, CellSpacing>& cells, std::map<int, int>& ink_starts) {
  if (cells.empty()) return;
  std::vector<std::tuple<int, int, int, CellSpacing>> clusters;
  auto* iter = pango_layout_get_iter(layout);
  do {
    auto* glyphs = pango_layout_iter_get_run_readonly(iter);
    if (!glyphs) continue;
    PangoGlyphItemIter item;
    for (auto valid = pango_glyph_item_iter_init_start(&item, glyphs, bytes.data());
         valid; valid = pango_glyph_item_iter_next_cluster(&item)) {
      auto fit = cells.upper_bound(item.start_index);
      if (fit == cells.begin() || std::prev(fit)->second.mode == CellSpacing::kNone) continue;
      int first = std::min(item.start_glyph, item.end_glyph), last = std::max(item.start_glyph, item.end_glyph);
      if (item.end_glyph < item.start_glyph) { ++first; ++last; }
      PangoRectangle ink, rect;
      pango_glyph_string_extents_range(glyphs->glyphs, first, last, glyphs->item->analysis.font, &ink, &rect);
      auto spacing = std::prev(fit)->second;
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

  std::optional<SkPath> Delimiter(std::u16string_view text, int pixels, int height) const {
    if (!font_ || text.empty() || text.size() > 2 || height <= 0) return {};
    int32_t index = 0;
    UChar32 character;
    U16_NEXT(text, index, static_cast<int32_t>(text.size()), character);
    if (index != static_cast<int32_t>(text.size())) return {};
    SkFont sk_font(typeface_, pixels);
    const auto glyph = sk_font.unicharToGlyph(character);
    if (!glyph) return {};
    const double unit = double(pixels) / units_;
    std::array<hb_ot_math_glyph_variant_t, 16> variants;
    for (unsigned start = 0;;) {
      unsigned count = variants.size();
      const unsigned total = hb_ot_math_get_glyph_variants(font_.get(), glyph, HB_DIRECTION_BTT,
                                                           start, &count, variants.data());
      for (auto variant : base::span(variants).first(count)) {
        if (variant.advance * unit >= height) return sk_font.getPath(variant.glyph);
      }
      start += count;
      if (!count || start >= total) break;
    }

    // Vertical assemblies are ordered bottom to top in an OpenType MATH table.
    std::array<hb_ot_math_glyph_part_t, 64> records;
    unsigned count = records.size();
    if (hb_ot_math_get_glyph_assembly(font_.get(), glyph, HB_DIRECTION_BTT, 0, &count, records.data(), nullptr)
        > records.size() || !count) return {};
    auto parts = base::span(records).first(count);
    const auto overlap = hb_ot_math_get_min_connector_overlap(font_.get(), HB_DIRECTION_BTT);
    double fixed = overlap, repeated = 0;
    for (const auto& part : parts) {
      const double advance = part.full_advance - overlap;
      if (advance <= 0) return {};
      ((part.flags & HB_OT_MATH_GLYPH_PART_FLAG_EXTENDER) ? repeated : fixed) += advance;
    }
    if (!repeated) return {};
    const int copies = std::max(0, base::ClampCeil((height / unit - fixed) / repeated));
    if (copies > 512) return {};
    SkPathBuilder assembly;
    float y = 0;
    for (const auto& part : parts) {
      auto path = sk_font.getPath(part.glyph);
      if (!path) return {};
      const int n = part.flags & HB_OT_MATH_GLYPH_PART_FLAG_EXTENDER ? copies : 1;
      for (int i = 0; i < n; ++i) {
        assembly.addPath(*path, 0, y);
        y -= (part.full_advance - overlap) * unit;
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
  struct Label { std::u16string_view text; gfx::Rect bounds; gfx::FontList font; bool stretch = false; std::optional<SkPath> glyph; };
  struct Rule { gfx::Point first, last; };
  int width = 0, above = 0, below = 0;
  std::optional<int> alignment_point;
  std::vector<Label> labels;
  std::vector<Rule> rules;
  void Place(MathBox child, int x, int y) {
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

MathBox MeasureMathCell(const WordMatrix& matrix, const WordMatrix::Cell& cell, const gfx::FontList& font, const MathMetrics& math) {
  const int h = font.GetHeight(), pad = std::max(1, h / 10);
  MathBox box;
  const int base_axis = math.AxisHeight(font);
  const int text_above = std::clamp(font.GetBaseline() - base_axis, 0, h);
  box.above = text_above;
  box.below = h - box.above;
  for (const auto& term : cell) {
    int x = box.width;
    if (term.kind == WordMatrix::Term::kText) {
      const auto face = term.family.empty() || term.family == matrix.family ? font : MathFont(matrix, term.family, font.GetFontSize());
      const int w = gfx::GetStringWidth(term.text, face), height = face.GetHeight();
      if (term.alignment_point && !box.alignment_point) box.alignment_point = x;
      const int above = std::clamp(face.GetBaseline() - base_axis, 0, height);
      box.above = std::max(box.above, above);
      box.below = std::max(box.below, height - above);
      box.labels.push_back({term.text, {x, -above, w, height}, face});
      box.width += w;
      continue;
    }
    if (term.kind == WordMatrix::Term::kDelimiter || term.kind == WordMatrix::Term::kMatrix) {
      const bool delimiter = term.kind == WordMatrix::Term::kDelimiter;
      std::vector<std::vector<MathBox>> rows;
      std::vector<int> widths, axes;
      int height = 0;
      for (const auto& entries : term.rows) {
        auto& row = rows.emplace_back();
        widths.resize(std::max(widths.size(), entries.size()));
        int up = 0, down = 0;
        for (const auto& entry : entries) {
          auto& measured = row.emplace_back(MeasureMathCell(matrix, entry, font, math));
          auto& width = widths[row.size() - 1];
          width = std::max(width, measured.width);
          up = std::max(up, measured.above);
          down = std::max(down, measured.below);
        }
        axes.push_back(height + up);
        height += up + down;
      }
      if (rows.empty()) continue;
      const int axis = delimiter ? axes.front() : height / 2;
      auto glyph = [&](std::u16string_view text, int at) {
        if (term.grow) {
          if (auto path = math.Delimiter(text, font.GetFontSize(), height)) {
            const auto ink = path->computeTightBounds();
            const int width = base::ClampCeil(ink.width()), extent = base::ClampCeil(ink.height());
            const int top = (height - extent) / 2 - axis;
            box.labels.push_back({text, {at, top, width, extent}, font, false, path->makeOffset(-ink.left(), -ink.top())});
            box.above = std::max(box.above, -top);
            box.below = std::max(box.below, top + extent);
            return width;
          }
        }
        const int width = gfx::GetStringWidth(text, font);
        if (width) box.labels.push_back({text, {at, term.grow ? -axis : -text_above, width, term.grow ? height : h},
                                        font, term.grow});
        return width;
      };
      int column = x + glyph(term.open, x);
      for (size_t c = 0; c < widths.size(); ++c) {
        if (c) column += delimiter ? glyph(term.separator, column) : std::max(1, h / 3);
        for (size_t r = 0; r < rows.size(); ++r) if (c < rows[r].size()) {
          using J = WordMatrix::Term::Justification;
          auto spec = term.column_ends.upper_bound(c);
          auto align = spec == term.column_ends.end() ? J::kCenter : spec->second;
          const int extra = widths[c] - rows[r][c].width;
          const int pos = column + (align == J::kRight ? extra : align == J::kLeft ? 0 : extra / 2);
          box.Place(std::move(rows[r][c]), pos, axes[r] - axis);
        }
        column += widths[c];
      }
      box.width = column + glyph(term.close, column);
      continue;
    }
    if (term.kind == WordMatrix::Term::kAccent) {
      auto body = MeasureMathCell(matrix, term.base, font, math);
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
        auto matrix = SkMatrix::ScaleTranslate(w / bounds.width(), 1, -bounds.left() * w / bounds.width(), -bounds.top());
        box.labels.push_back({{}, {x + base::ClampRound((width - w) / 2), bottom - height,
                                  base::ClampCeil(w), height}, font, false, path->makeTransform(matrix)});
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
    if (term.kind == WordMatrix::Term::kFunction) {
      box.Place(MeasureMathCell(matrix, term.base, font, math), x, 0);
      box.Place(MeasureMathCell(matrix, term.sub, font, math), box.width + pad, 0);
      continue;
    }
    if (term.kind == WordMatrix::Term::kNary) {
      auto body = MeasureMathCell(matrix, term.base, font, math);
      const int pixels = font.GetFontSize();
      const int extent = term.grow ? std::clamp(body.above + body.below, pixels + pixels / 4, std::max(512, pixels * 2)) : pixels;
      const auto face = MathFont(matrix, matrix.family, extent);
      const auto small = MathFont(matrix, matrix.family, math.ScriptSize(pixels));
      auto sub = MeasureMathCell(matrix, term.sub, small, math);
      auto sup = MeasureMathCell(matrix, term.sup, small, math);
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
      auto body = MeasureMathCell(matrix, term.base, font, math);
      const int top = -body.above - 2 * pad, bottom = body.below - pad;
      if (!term.degree.empty()) {
        auto small = font.DeriveWithSizeDelta(std::max(1, font.GetFontSize() / 2) - font.GetFontSize());
        auto degree = MeasureMathCell(matrix, term.degree, small, math);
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
    if (term.kind == WordMatrix::Term::kScript) {
      auto base = MeasureMathCell(matrix, term.base, font, math);
      const int script_x = x + base.width;
      const int pixels = font.GetFontSize();
      const auto small = MathFont(matrix, matrix.family, math.ScriptSize(pixels));
      const int small_axis = math.AxisHeight(small);
      int rise = math.Metric(HB_OT_MATH_CONSTANT_SUPERSCRIPT_SHIFT_UP, pixels, std::max(h / 3, base.above - h / 8) + base_axis - small_axis) - base_axis + small_axis;
      int drop = math.Metric(HB_OT_MATH_CONSTANT_SUBSCRIPT_SHIFT_DOWN, pixels, std::max(h / 4, base.below - h / 8) - base_axis + small_axis) + base_axis - small_axis;
      auto upper = MeasureMathCell(matrix, term.sup, small, math);
      auto lower = MeasureMathCell(matrix, term.sub, small, math);
      if (!term.sup.empty()) {
        rise = std::max(rise, upper.below - base_axis + math.Metric(HB_OT_MATH_CONSTANT_SUPERSCRIPT_BOTTOM_MIN, pixels, 0));
        rise = std::max(rise, base.above + small_axis - math.Metric(HB_OT_MATH_CONSTANT_SUPERSCRIPT_BASELINE_DROP_MAX, pixels, h));
      }
      if (!term.sub.empty() && !term.sup.empty()) {
        const int gap = math.Metric(HB_OT_MATH_CONSTANT_SUB_SUPERSCRIPT_GAP_MIN, pixels, pad);
        drop = std::max(drop, gap + upper.below + lower.above - rise);
      }
      box.Place(std::move(base), x, 0);
      if (!term.sup.empty()) box.Place(std::move(upper), script_x, -rise);
      if (!term.sub.empty()) box.Place(std::move(lower), script_x, drop);
      continue;
    }
    auto top = MeasureMathCell(matrix, term.numerator, font, math);
    auto bottom = MeasureMathCell(matrix, term.denominator, font, math);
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
}  // namespace

gfx::Size LayoutWordMatrix(const WordMatrix& matrix, gfx::Canvas* canvas, gfx::Size bounds, int* baseline) {
  const int pixels = matrix.font_size > 0 ? matrix.font_size : 16;
  const auto font = MathFont(matrix, matrix.family, pixels);
  const MathMetrics math(font);
  auto cell = MeasureMathCell(matrix, matrix.expression, font, math);
  if (!matrix.display_lines.empty()) {
    std::vector<MathBox> rows;
    int left = 0, right = 0;
    for (const auto& line : matrix.display_lines) {
      const auto& row = rows.emplace_back(MeasureMathCell(matrix, line, font, math));
      const int anchor = matrix.justification == "centerGroup" ? row.alignment_point.value_or(0) : 0;
      left = std::max(left, anchor);
      right = std::max(right, row.width - anchor);
    }
    int top = -rows.front().above;
    for (auto& row : rows) {
      int x = 0;
      if (matrix.justification == "center") x = (right - row.width) / 2;
      else if (matrix.justification == "right") x = right - row.width;
      else if (matrix.justification == "centerGroup") x = left - row.alignment_point.value_or(0);
      const int axis = top + row.above;
      top = axis + row.below;
      cell.Place(std::move(row), x, axis);
    }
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
      canvas->Scale(1, float(rect.height()) / face.GetHeight());
      canvas->DrawStringRectWithFlags(label.text, face, ink, gfx::Rect(rect.width(), face.GetHeight()), flags);
      canvas->Restore();
    } else canvas->DrawStringRectWithFlags(label.text, face, ink, rect, flags);
  }
  for (const auto& rule : cell.rules) canvas->DrawLine(rule.first + origin, rule.last + origin, ink);
  canvas->Restore();
  return size;
}

WordInlineLayout::WordInlineLayout(const Block& block, gfx::Insets insets, int width, int max_image_height,
                                   int first_indent, WordMetrics& metrics) {
  const int available = std::max(1, width - insets.width());
  left_inset_ = insets.left();
  auto* context = pango_font_map_create_context(WordFontMap(block.embedded_fonts));
  pango_context_set_base_dir(context, block.bidi ? PANGO_DIRECTION_RTL : PANGO_DIRECTION_LTR);
  layout_.reset(pango_layout_new(context), g_object_unref);
  g_object_unref(context);
  auto* layout = layout_.get();
  pango_layout_set_auto_dir(layout, false);
  pango_layout_set_wrap(layout, block.break_latin_words ? PANGO_WRAP_CHAR : PANGO_WRAP_WORD_CHAR);
  pango_layout_set_width(layout, available * PANGO_SCALE);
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
  std::map<size_t, int> image_widths;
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
  for (size_t r = 0; r <= block.runs.size(); ++r) {
    while (images_.size() < block.pictures.size() && block.pictures[images_.size()].before_run == r) {
      const auto& object = block.pictures[images_.size()];
      int object_baseline = 0;
      auto size = InlineObjectSize(object, &object_baseline);
      if (object.note_rule != InlinePicture::NoteRule::kNone) {
        size.set_width(object.note_rule == InlinePicture::NoteRule::kContinuation ? available : std::max(1, available / 3));
        if (!size.height()) size.set_height(font.GetHeight());
      }
      const double scale = std::min({1., double(available) / size.width(), double(max_image_height) / size.height()});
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
    size_t consumed = 0;
    while (point != hyphens.end() && *point <= display_offset + displayed.size()) {
      const size_t split = *point++ - display_offset;
      AppendText(run, displayed.substr(consumed, split - consumed), font, bytes, attrs, block, 0xad, cells, small_cap_sources_);
      display_only_.emplace_back(bytes.size(), 2);
      AppendText(run, u"\u00ad", font, bytes, attrs, block, following[r], cells, small_cap_sources_);
      resets[bytes.size()] = offset + std::min(split, run.text.size());
      consumed = split;
    }
    AppendText(run, displayed.substr(consumed), font, bytes, attrs, block, following[r], cells, small_cap_sources_);
    display_offset += displayed.size();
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
  length_ = bytes.size();
  pango_layout_set_text(layout, bytes.data(), bytes.size());
  std::map<int, int> ink_starts;
  if (!cells.empty()) {
    pango_layout_set_width(layout, -1);
    pango_layout_set_attributes(layout, attrs);
    auto* spaced = pango_attr_list_copy(attrs);
    ApplyCellSpacing(layout, spaced, bytes, cells, ink_starts);
    pango_attr_list_unref(attrs);
    attrs = spaced;
    pango_layout_set_width(layout, available * PANGO_SCALE);
  }
  pango_layout_set_attributes(layout, attrs);
  if (block.hyphen_zone > 0 && !hyphens.empty()) {
    pango_layout_set_justify(layout, false);
    // Keep the word on the following line when its preceding space falls in
    // the compatibility zone. Use shaped advances, including bidi runs.
    for (int i = 0; i < pango_layout_get_line_count(layout); ++i) {
      auto* line = pango_layout_get_line_readonly(layout, i);
      const int end = line->start_index + line->length;
      if (line->length < 2 || !std::ranges::binary_search(display_only_, std::pair<size_t, size_t>{size_t(end - 2), 2})) continue;
      int start = end;
      while (start > line->start_index) {
        int prev = start;
        UChar32 ch;
        // SAFETY: ICU bounds the backwards step by the current UTF-8 line start.
        UNSAFE_BUFFERS(U8_PREV(bytes.data(), line->start_index, prev, ch));
        if (!u_isalpha(ch) && !u_getCombiningClass(ch) && ch != 0xad) break;
        start = prev;
      }
      if (start == line->start_index || start == end || end == static_cast<int>(bytes.size())) continue;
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
      if (available - indent - double(advance) / PANGO_SCALE > block.hyphen_zone) continue;
      int after = end + 1;
      while (after < static_cast<int>(bytes.size()) && U8_IS_TRAIL(bytes[after])) ++after;
      auto* updated = pango_attr_list_copy(attrs);
      Attribute(updated, pango_attr_allow_breaks_new(false), start, after);
      pango_layout_set_attributes(layout, updated);
      pango_attr_list_unref(attrs);
      attrs = updated;
    }
    pango_layout_set_justify(layout, alignment == "justified");
  }
  pango_attr_list_unref(attrs);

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
        ((!page_breaks.empty() && page_breaks.back() == line->start_index) ||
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
    const int baseline = base::ClampAdd(y, ascent);
    const int bottom = base::ClampAdd(y, h);
    lines_.push_back({y, bottom, x, baseline, line});
    int end = line->start_index + line->length;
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
      picture.Offset(x + PANGO_PIXELS(std::min(leading, trailing)), baseline - picture.height());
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
      start = cap->first + g_unichar_to_utf8(u_toupper(cap->second), nullptr);
      ++cap;
    }
    result.append(source.substr(start - origin, end_byte - start));
  };
  for (auto it = std::ranges::lower_bound(display_only_, start, {}, &std::pair<size_t, size_t>::first);
       it != display_only_.end() && it->first < end; ++it) {
    append_to(it->first);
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
  for (const auto& span : leaders_)
    if (span.baseline >= clip.y() - font_size_ && span.baseline <= clip.bottom() + font_size_)
      DrawWordTabLeader(*canvas, span.leader, span.left, span.right, span.baseline, font_size_, foreground_);
  canvas->Restore();
}
}  // namespace croffice
