#ifndef CROFFICE_OFFICE_DOCUMENT_H_
#define CROFFICE_OFFICE_DOCUMENT_H_

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <variant>
#include <vector>

#include "base/files/file_path.h"
#include "base/numerics/safe_conversions.h"
#include "base/functional/function_ref.h"
#include "base/functional/callback.h"
#include "base/containers/flat_map.h"
#include "base/containers/lru_cache.h"
#include "base/containers/span.h"
#include "crOffice/engine/sheet_commands.h"
#include "crOffice/engine/word_format.h"
#include "crOffice/word_draft.h"
#include "third_party/skia/include/core/SkBitmap.h"
#include "third_party/skia/include/core/SkPicture.h"
#include "third_party/skia/include/core/SkPath.h"
#include "ui/gfx/range/range.h"
#include "ui/gfx/geometry/rect.h"
#include "ui/gfx/geometry/rect_f.h"
#include "ui/gfx/geometry/transform.h"
#include "ui/gfx/geometry/insets.h"
#include "ui/gfx/geometry/point_f.h"

namespace base { class Time; }
namespace re2 { class RE2; }
namespace gfx { class FontList; }

namespace croffice {

// Offsets in the decoded base text. The index identifies the original rPh
// element, including when several cells share a string table entry.
struct PhoneticSpan {
  size_t index;
  size_t start;
  size_t end;
  std::u16string reading;
  bool operator==(const PhoneticSpan&) const = default;
};

enum class SheetUnderline { kNone, kSingle, kDouble, kSingleAccounting, kDoubleAccounting };

enum class CellInputType { kBlank, kText, kNumber, kBoolean, kFormula };

// An XML-ineligible prefix distinguishes an external target from a Word bookmark name.
inline constexpr char kExternalLink = '\x1f';
inline constexpr char kWordPercentLink = '\x1e';

enum class WordReferenceNumber { kText, kCurrent, kRelative, kFull };

enum class WordFieldNumber { kDefault, kArabic, kUpperRoman, kLowerRoman, kUpperLetter, kLowerLetter, kOrdinal };

struct Run;
namespace ooxml { struct Node; }
struct WordTextOutline;
struct SlideGradient;
struct WordShading;
struct SlidePictureFill;
struct WordFieldLocale;
struct WordTableAggregate;
struct WordPropertyField {
  enum class Clock { kNone, kDate, kTime, kCreated, kSaved, kPrinted };
  base::Time metadata_time;
  struct Condition {
    struct Operand {
      std::string value;
      bool bookmark = false, quoted = false;
      enum class Page { kNone, kNumber, kCount, kSection, kSectionPages } page = Page::kNone;
      WordFieldNumber format = WordFieldNumber::kDefault;
      std::shared_ptr<const WordPropertyField> date;
      std::string numeric_picture;
    };
    Operand left, right;
    std::string comparison;
    std::u16string yes, no;
    bool UsesPage() const { return left.page != Operand::Page::kNone || right.page != Operand::Page::kNone; }
    const std::u16string& Choose(const std::u16string& lhs, const std::u16string& rhs, const WordFieldLocale& locale) const;
  };
  std::optional<Condition> condition;
  std::shared_ptr<const WordTableAggregate> form_calculation;
  std::string calculated_form_name;
  Clock clock = Clock::kNone;
  enum class FileName { kNone, kName, kPath };
  FileName file_name = FileName::kNone;
  std::u16string FileNameText(const base::FilePath& path) const;
  bool revision_number = false;
  bool form_clock = false, word_count = false, character_count = false;
  std::string picture, language, calendar;
  std::u16string ResultSlice(const Run& run, const std::u16string& result_text) const;
  std::optional<std::u16string> FormatClock(base::Time instant) const;
  std::shared_ptr<const std::u16string> value;
  size_t cached_length = 0;
};

struct WordCaptionField {
  std::string target, format;
  size_t cached_length = 0;
  int heading = 0;
  bool listnum = false, autonum = false;
  std::u16string number_suffix = u".";
  int list_level = -1, list_definition = 0;
  std::optional<int> reset;
  bool repeat = false, hide = false, locked = false;
  WordReferenceNumber numbering = WordReferenceNumber::kText;
  bool style_ref = false, number_only = false, last_on_page = false, character_style = false;
};

struct DrawingReflection {
  float dx = 0, dy = 0, sx = 1, sy = 1, anchor_x = 0, anchor_y = 1;
  float start_alpha = 1, end_alpha = 0, start = 0, end = 1, fade_angle = 0, blur = 0;
  float skew_x = 0, skew_y = 0;
  bool rotate = true;
  float Padding(gfx::Size size) const {
    auto overflow = [](int extent, float scale, float anchor, float offset) {
      const float start = offset + extent * anchor * (1 - scale);
      const float end = start + extent * scale;
      return std::max({0.f, -std::min(start, end), std::max(start, end) - extent});
    };
    if (!rotate) {
      const float diagonal = std::hypot(float(size.width()), float(size.height()));
      return std::hypot(dx, dy) + diagonal * (std::abs(sx - 1) + std::abs(sy - 1) +
          std::abs(skew_x * sy) + std::abs(skew_y * sx)) + 2 * blur;
    }
    return std::max(overflow(size.width(), sx, anchor_x, dx) + std::abs(skew_x * sy) * size.height(),
                    overflow(size.height(), sy, anchor_y, dy) + std::abs(skew_y * sx) * size.width()) + 2 * blur;
  }
};
struct DrawingShadow {
  float x = 0, y = 0, blur = 0;
  uint32_t color = 0;
  bool rotate = true;
  bool operator==(const DrawingShadow&) const = default;
};

struct WordListNumber {
  int list_id = 0, story = -1;
  std::vector<int64_t> counters;
  std::vector<size_t> offsets;
  std::u16string full, current;
  std::u16string_view ReferenceText(WordReferenceNumber mode, const WordListNumber* source) const;
};

struct WordRuby;

struct WordFieldLocale {
  WordFieldLocale();
  std::optional<double> Parse(std::string_view text) const;
  std::optional<std::u16string> FormatReference(std::u16string_view value, std::string_view picture) const;
  std::string decimal = ".", separator = ",";
};

struct WordTableInputs {
  enum Kind { kSum, kAverage, kCount, kMin, kMax, kProduct } kind = kSum;
  std::vector<double> literals;
  std::vector<size_t> computed;
  std::vector<size_t> directions;
  std::vector<std::pair<bool, int>> axes;  // Row/column, one-based index or zero for current.
  std::vector<CellRange> ranges;
};

struct WordTableAggregate {
  struct Operand { std::optional<CellAddress> cell; std::string bookmark; };
  // A size_t token refers to a group of range or positional inputs.
  struct Defined { size_t expression; };
  using Expression = std::vector<std::variant<std::string, Operand, size_t, Defined>>;
  // Computed aggregate arguments precede the expressions which consume them.
  std::vector<Expression> expressions;
  std::vector<WordTableInputs> groups;
};

struct ParagraphBorder;
struct Run {
  std::u16string text;
  bool bold = false;
  bool italic = false;
  bool complex_bold = false;
  bool complex_italic = false;
  bool UsesComplexStyle(int32_t character) const;
  int size = 0;  // Logical pixels used by the layout engine.
  int half_points = 0;
  int complex_half_points = 0;
  std::string family;
  std::string east_asian_family;
  std::string high_ansi_family;
  std::string complex_family;
  bool east_asian_hint = false;
  bool snap_to_grid = true;
  std::string language;
  std::string east_asian_language, bidi_language;
  bool korean_language = false;
  bool chinese_language = false;
  bool chinese_charset = false;
  bool math_source = false;
  std::optional<bool> sheet_bold, sheet_italic;
  std::optional<SheetUnderline> sheet_underline;
  std::optional<bool> sheet_strike;
  enum class Underline { kNone, kSingle, kDouble, kWords };
  static std::optional<Underline> ParseUnderline(std::string_view value);
  static std::string_view UnderlineName(Underline value);
  Underline underline = Underline::kNone;
  enum class LinePattern { kSolid, kHeavy, kDotted, kDashed, kLongDash, kDotDash, kDotDotDash, kWavy, kDoubleWave };
  std::optional<uint32_t> underline_color;  // DrawingML ARGB, including transparent fills.
  std::shared_ptr<const SlideGradient> underline_gradient;
  std::shared_ptr<const WordShading> underline_pattern;
  bool underline_follows_text = false;
  bool HasUnderlineBrush() const {
    return underline_gradient || underline_pattern || (underline_follows_text && (text_gradient || text_pattern || text_no_fill));
  }
  bool heavy_underline = false;
  LinePattern slide_underline = LinePattern::kSolid;
  bool small_caps = false, all_caps = false;
  bool double_strike = false;
  std::optional<std::pair<int, int>> fit_text;  // Group ID and width in twips.
  float tracking = 0;  // Extra advance in CSS pixels per character cluster.
  bool strike = false;
  std::optional<uint32_t> highlight;
  bool hidden = false;
  bool no_proof = false;
  bool drawing_text = false, kumimoji = false;
  bool complex_script = false;
  bool rtl = false;
  // New text in an empty paragraph can take its direct properties from the mark.
  enum class Properties { kLeaf, kMark, kParagraphStyle };
  Properties properties = Properties::kLeaf;
  // A cleared fragment can receive further edits before save. Diff those against this style.
  std::shared_ptr<const Run> cleared_word_base;
  // Only used in the flattened save snapshot, never in editable text.
  std::optional<std::string> split_style;
  int footnote_id = -1;
  int endnote_id = -1;
  bool endnote_mark = false;
  bool footnote_mark = false;
  enum class Baseline { kNormal, kSuperscript, kSubscript };
  Baseline baseline = Baseline::kNormal;
  float baseline_rise = 0;
  int word_position = 0;  // Signed half-points above the baseline.
  int slide_font_hundredths = 0;
  enum class NumericSpacing { kDefault, kProportional, kTabular };
  enum class NumericForm { kDefault, kLining, kOldStyle };
  NumericSpacing numeric_spacing = NumericSpacing::kDefault;
  uint32_t stylistic_sets = 0;
  std::optional<bool> contextual_alternates;
  NumericForm numeric_form = NumericForm::kDefault;
  std::optional<uint8_t> ligatures;  // Standard, contextual, historical, discretionary bits.
  bool no_punctuation_kerning = false;
  int kerning_threshold = 0;  // Hundredths of a point.
  enum class Emphasis { kNone, kDot, kCircle, kComma, kUnderDot };
  Emphasis emphasis = Emphasis::kNone;
  std::vector<PhoneticSpan> phonetics;  // Stored on the first spreadsheet run.
  using FieldNumber = WordFieldNumber;
  using ReferenceNumber = WordReferenceNumber;
  ReferenceNumber reference_number = ReferenceNumber::kText;
  FieldNumber field_number = FieldNumber::kDefault;
  std::optional<std::pair<size_t, size_t>> relative_page_source;
  bool toc_page = false, missing_field_separator = false;
  static constexpr uint32_t kFormShadeRGB = 0xdbdbdb;
  bool form_shading = false;
  std::shared_ptr<const std::u16string> word_field_cache;
  bool permission_locked = false;
  bool IsProtectedField() const { return permission_locked || word_field_cache || slide_field; }
  bool field_content = false, ref_char_format = false, slide_field = false;
  // Cached result spans share the field length so the last span can grow on refresh.
  std::shared_ptr<const size_t> text_reference;
  size_t reference_offset = 0;
  std::u16string ReferenceSlice(std::u16string_view value) const;
  bool note_reference = false;
  bool dirty_page_field = false, field_marked_dirty = false;
  enum class SectionField { kNone, kNumber, kPages };
  SectionField section_field = SectionField::kNone;
  std::string page_number_picture;
  bool story_suffix = false;
  std::shared_ptr<const WordCaptionField> caption;
  bool caption_continuation = false;
  std::optional<int64_t> hidden_sequence_number;
  std::optional<std::u16string> sequence_result;
  std::shared_ptr<const std::u16string> set_bookmark_value, assigned_reference;
  std::shared_ptr<const WordPropertyField> property_result;
  using ConditionValues = std::array<std::shared_ptr<const std::u16string>, 2>;
  std::shared_ptr<const ConditionValues> assigned_condition;
  std::shared_ptr<const std::pair<std::u16string, std::u16string>> word_kinsoku;
  bool strict_japanese_breaks = false;
  std::shared_ptr<const WordTableAggregate> table_aggregate;
  std::string table_number_format;
  std::string field_code;
  std::string field_target;
  size_t origin = 0;
  int bookmark_link = -1, slide_hover_link = -1;
  std::shared_ptr<const std::string> edited_bookmark;
  std::optional<uint32_t> rgb;
  // Explicit spreadsheet input keeps a literal "=..." or "001" distinct from a formula or number.
  std::optional<CellInputType> input_type;
  std::optional<bool> quote_prefix;
  bool cleared_cell = false;
  std::string symbol_font;
  bool source_break = false;
  enum class Clear { kNone, kLeft, kRight, kAll };
  Clear break_clear = Clear::kNone;
  bool hard_page_break = false;
  bool column_break = false;
  std::optional<DrawingShadow> shadow, inner_shadow, glow;
  std::shared_ptr<const SlideGradient> text_gradient;
  std::shared_ptr<const SlidePictureFill> text_picture;
  std::shared_ptr<const WordShading> text_pattern;
  bool HasTextBrush() const { return text_gradient || text_pattern || text_picture; }
  uint8_t text_alpha = 255;
  uint32_t TextColor() const { return (uint32_t(text_alpha) << 24) | rgb.value_or(0); }
  bool text_no_fill = false;
  std::optional<std::pair<uint32_t, float>> text_line;
  std::shared_ptr<const WordTextOutline> outline_style;
  std::shared_ptr<const WordRuby> ruby;
  struct CombinedText {
    std::string id, brackets;
    bool operator==(const CombinedText&) const = default;
  };
  std::optional<CombinedText> combined;
  bool rotated_text = false;
  bool special_vanish = false;
  std::string character_style;  // Word character style ID, independent of direct formatting.
  std::shared_ptr<const ParagraphBorder> character_border;
  bool operator==(const Run&) const = default;
};

struct WordRuby {
  std::vector<Run> guides;
  std::string alignment;
  int raise = -1;
};

struct SheetThemeColor {
  int slot;
  double tint;
  auto operator<=>(const SheetThemeColor&) const = default;
};

struct SheetPaint {
  std::optional<uint32_t> rgb;
  std::optional<SheetThemeColor> theme;
  auto operator<=>(const SheetPaint&) const = default;
};

using SheetThemePalette = std::array<std::array<SheetPaint, 10>, 6>;

// A missing property is preserved, including when inserting text at the caret.
struct CharacterFormat {
  std::optional<bool> bold;
  std::optional<bool> italic;
  std::optional<std::string> family;
  std::optional<int> half_points;
  std::optional<uint32_t> rgb;
  std::optional<Run::Underline> underline;
  std::optional<bool> strike;
  std::optional<std::optional<uint32_t>> highlight;
  std::optional<Run::Baseline> baseline;
  std::optional<SheetThemeColor> sheet_theme;
  bool clear_direct_formatting = false;
  std::optional<std::string> character_style;
  int bookmark_index = -1;
  std::shared_ptr<const std::string> bookmark;
  bool Apply(Run& run, std::u16string_view text, bool all_scripts = false) const;
  bool operator==(const CharacterFormat&) const = default;
};

inline constexpr size_t kMaxDocumentBlocks = 200000;

struct PackageData;
using WordFieldValues = std::map<std::pair<size_t, size_t>, std::u16string>;
struct WordSection;
struct WordRelativeSize {
  struct Axis { std::string from; double fraction = 0; };
  Axis width, height;
  gfx::Size Resolve(const WordSection& section, int64_t page, gfx::Size original) const;
};
struct WordShapeAnchor {
  std::shared_ptr<const gfx::Transform> orientation;
  WordRelativeSize relative_size;
  gfx::Rect ResizedBounds(const WordSection& page, int64_t number, gfx::Rect bounds) const;
  bool center_x = false;
  bool center_y = false;
  bool relative_to_margin = false;
  enum class Origin { kPage, kMargin, kColumn, kParagraph };
  Origin horizontal = Origin::kPage, vertical = Origin::kPage;
  bool layout_in_cell = false;
  gfx::Rect cell_drawing;
  std::string cell_x_align, cell_y_align;
  gfx::Vector2d Offset(const WordSection& page, gfx::Rect paragraph = {}, int64_t number = 1, bool table_cell = false) const;
};

struct WordPolygon {
  std::string move_id;
  std::vector<gfx::PointF> points;
  uint32_t color;
  WordShapeAnchor anchor;
  SkPath path, line_ends;
  std::optional<uint32_t> stroke;
  float stroke_width = 1;
  size_t autofit_story = SIZE_MAX;
};

struct WordGrid {
  enum class Characters { kNone, kSpacing, kSnap };
  Characters characters = Characters::kNone;
  float line_pitch = 0;
  bool preserve_punctuation = false, contain_punctuation = false;
  float character_pitch = 0;
  float spacing = 0;
  bool operator==(const WordGrid&) const = default;
};

struct CellBorder {
  enum Kind { kAbsent, kSingle, kThick, kDouble, kDotted, kDashed, kDotDash, kDotDotDash, kTriple, kNil };
  Kind kind = kAbsent;
  int eighth_points = 0;
  uint32_t rgb = 0;
  bool operator==(const CellBorder&) const = default;
};

struct ParagraphBorder {
  CellBorder edge;
  int space = 0;  // Points between text and the border.
  std::string style;
  bool shadow = false, frame = false;
  bool operator==(const ParagraphBorder&) const = default;
};
using ParagraphBorders = std::array<ParagraphBorder, 6>;  // Left, right, top, bottom, between, bar.
struct WordShading {
  enum Pattern { kClear, kPercent, kHorizontal, kVertical, kDown, kUp, kCross, kDiagonalCross, kTile };
  uint32_t background = 0xffffff;
  uint32_t foreground = 0;
  Pattern pattern = kClear;
  int coverage = 0;  // Percentage or line thickness in an eight-pixel tile.
  // Foreground pixels in an eight-by-eight preset tile, stored row by row.
  uint64_t tile = 0;
  bool operator==(const WordShading&) const = default;
};

struct WordTablePosition {
  bool allow_overlap = true;
  gfx::Rect Bounds(const WordSection& section, int64_t page, gfx::Rect column, int anchor, gfx::Size size) const;
  std::string horizontal, vertical, x_align, y_align;
  int x = 0, y = 0;
  gfx::Insets distance;
};

struct WordFrame {
  int drop_lines = 0;
  bool margin_cap = false;
  int width = 0, height = 0, x = 0, y = 0, horizontal_space = 0, vertical_space = 0;
  std::string horizontal, vertical, x_align, y_align, wrap, height_rule;
  std::map<std::string, std::string> properties;
  bool operator==(const WordFrame&) const = default;
};

struct WordFonts;
struct WordCellMarkFormat {
  Run inherited;
  Run formatted;
};

struct ParagraphFormat {
  std::shared_ptr<const WordCellMarkFormat> cell_mark_format;
  std::shared_ptr<const WordFonts> embedded_fonts;
  std::shared_ptr<const WordFrame> frame;
  int outline = 9, style_outline = 9;
  bool heading_style = false;
  bool title_style = false;
  std::optional<WordShading> paragraph_fill;
  std::shared_ptr<const ParagraphBorders> paragraph_borders;
  bool mirror_indents = false, adjust_right_indent = true;
  bool snap_lines = true;
  std::string style;
  std::string next_style;
  Run mark;
  std::string alignment;
  bool bidi = false;
  std::string_view DisplayAlignment() const;
  std::string WordAlignment(std::string_view display) const;
  std::shared_ptr<const std::pair<std::u16string, std::u16string>> kinsoku;
  float hyphen_zone = 0;
  unsigned consecutive_hyphen_limit = 0;
  bool auto_hyphenation = false, suppress_hyphens = false, hyphenate_caps = true;
  bool break_latin_words = false, relax_east_asian_breaks = false, hang_punctuation = false, compress_start_punctuation = false;
  enum class Compression { kNone, kPunctuation, kPunctuationAndKana };
  Compression compression = Compression::kNone;
  enum class TextAlignment { kAuto, kTop, kCenter, kBaseline, kBottom };
  TextAlignment text_alignment = TextAlignment::kAuto;
  uint32_t page_rgb = 0xffffff;
  bool yen_for_backslash = false;
  bool space_for_underline = false, split_page_break_mark = false;
  bool trim_underlined_spaces = false;
  bool justify_soft_breaks = false, balance_space_width = false;
  bool contextual_spacing = false;
  bool auto_space_latin = false, auto_space_digits = false;
  int space_before = 0;
  int space_after = 0;
  int before_lines = 0, after_lines = 0;  // Hundredths of a line.
  bool auto_before = false, auto_after = false;
  bool fixed_auto_spacing = false;
  int line = -1;
  enum class LineRule { kAuto, kExact, kAtLeast };
  LineRule line_rule = LineRule::kAuto;
  Run list_marker;
  std::string list_suffix;
  std::string list_alignment;
  int num_id = 0;
  int level = 0;
  bool page_break = false;
  int left_indent = 0;
  int right_indent = 0;
  int first_indent = 0;
  // A later bidi override can change which physical side an inherited start
  // indent occupies. Resolve both directions while traversing the style chain.
  struct SideIndent { int pixels = 0; std::optional<int> chars; };
  std::array<std::array<SideIndent, 2>, 2> word_side_indents;
  std::optional<int> first_indent_chars;
  bool widow_control = true;
  bool suppress_line_numbers = false;
  bool keep_lines = false;
  bool keep_next = false;
  struct TabStop {
    enum Alignment { kStart, kCenter, kEnd, kDecimal };
    Alignment alignment;
    enum class Leader { kNone, kDot, kHyphen, kUnderscore, kHeavy, kMiddleDot };
    Leader leader = Leader::kNone;
  };
  std::set<int> bar_tabs;  // Twips from the leading margin, independent of text advances.
  std::map<int, TabStop> tabs;  // Keyed by document twips from the leading margin.
  bool ignore_numbering_indent = false;
  int default_tab = 0;
  char16_t decimal_symbol = u'.';
  int right_tab = 0;
  TabStop::Leader right_leader = TabStop::Leader::kNone;
};

struct WordPictureBullet {
  std::string part;
  gfx::Size size;
  int count = 1;
  gfx::Size Bounds() const { return {base::saturated_cast<int>(int64_t(size.width()) * count), size.height()}; }
};
struct ListLevel {
  int start = 0;
  int restart = -1;
  std::string format;
  std::u16string pattern;
  bool legal = false;
  bool restart_after_section = false;
  std::shared_ptr<const WordPictureBullet> picture;
};

struct WordMatrix {
  struct Term {
    enum Kind { kText, kBar, kNoBar, kLinear, kSkewed, kScript, kRadical, kDelimiter, kMatrix, kEquationArray, kNary, kFunction, kAccent, kGroupChar, kOverUnderBar, kLowerLimit, kUpperLimit, kPreScript, kBorderBox, kPhantom, kBox, kSizedArgument } kind = kText;
    bool keep_box = false;
    int argument_size = 0;
    std::u16string text;
    std::string family;
    bool alignment_point = false, manual_break = false;
    unsigned break_alignment = 0;
    int font_size = 0;
    bool bold = false, italic = false;
    std::optional<uint32_t> rgb;
    std::u16string open, separator, close;
    bool match_delimiter = false, grow = true, stacked_limits = false, small_fraction = false;
    std::array<bool, 8> border_rules{};  // Left, top, right, bottom, horizontal, vertical, rising, falling.
    bool phantom_visible = true, zero_width = false, zero_ascent = false, zero_descent = false;
    bool group_above = false, group_align_top = true;
    bool max_distribution = false, object_distribution = false, hide_placeholders = false;
    enum class Justification { kLeft, kCenter, kRight };
    std::map<size_t, Justification> column_ends;
    std::string base_justification;
    int row_rule = 0, row_spacing = 0, column_rule = 0, column_gap = 0, minimum_column_twips = 0;
    std::vector<std::vector<std::vector<Term>>> rows;
    std::vector<Term> numerator, denominator, base, sub, sup, degree;
  };
  static constexpr std::u16string_view kBreakOperators = u"+-−±∓×÷*/=≠≈≡<>≤≥∧∨∩∪";
  using Cell = std::vector<Term>;
  Cell expression;
  std::vector<Cell> display_lines;
  std::string family, justification, break_binary, break_subtraction;
  int left_margin = 0, right_margin = 0;
  int wrap_indent = 96;
  bool wrap_right = false;
  std::shared_ptr<const WordFonts> fonts;
  int font_size = 0;
  std::optional<uint32_t> rgb;
};

struct WordComment {
  std::u16string author, text;
  size_t depth = 0;
  std::string paragraph_id;
  bool resolved = false, can_resolve = false;
  struct Mention { size_t start, length; std::string id, person; std::u16string identity; };
  std::vector<Mention> mentions;
  struct TextStyle { gfx::Range range; bool bold; std::optional<uint32_t> rgb; };
  std::vector<TextStyle> styles;
  bool can_reply = false;
  bool can_set_author = false;
  std::string comment_id;
};
using WordCommentThread = std::vector<WordComment>;

struct WordCheckboxValue;
struct WordFormChoices {
  enum class Input { kText, kNumber, kDate, kUpper, kLower, kTitle, kFirstCapital };
  Input input = Input::kText;
  std::string format, language;
  size_t mapping_group = SIZE_MAX;
  std::string date_storage;
  std::string MappedText(const WordCheckboxValue& value) const;
  bool ReadMappedText(std::string_view raw, WordCheckboxValue& value) const;
  std::optional<std::u16string> FormatInput(std::u16string_view value, std::string* iso_date = nullptr, double* parsed_number = nullptr,
      bool displayed_date = false) const;
  bool dropdown = false, text_input = false, content_list = false, date_picker = false;
  enum class Calendar { kGregorian, kJapanese, kTaiwan, kHijri, kThai, kKorean };
  Calendar calendar = Calendar::kGregorian;
  bool multiline = false, content_locked = false, checkbox_control = false, temporary = false;
  std::vector<std::string> item_values;
  std::u16string placeholder;
  size_t ItemCount() const { return content_list ? item_values.size() : labels.size(); }
  size_t max_length = 0;
  size_t TextLimit(std::u16string_view text) const {
    if (!max_length || text.size() <= max_length) return text.size();
    size_t end = 0;
    for (size_t count = 0; end < text.size() && count < max_length; ++count) {
      char16_t unit = text[end++];
      if (unit >= 0xd800 && unit <= 0xdbff && end < text.size() &&
          text[end] >= 0xdc00 && text[end] <= 0xdfff) ++end;
    }
    return end;
  }
  bool AcceptsText(std::u16string_view before, std::u16string_view after) const {
    if (TextLimit(after) == after.size()) return true;
    if (after.size() >= before.size()) return false;
    // A producer can save an overlong value. Allow deleting from it.
    size_t offset = 0;
    for (char16_t c : before) if (offset < after.size() && c == after[offset]) ++offset;
    return offset == after.size();
  }
  int size = 16;
  std::array<std::string, 2> fonts;
  std::vector<std::u16string> labels;
};

struct WordCheckboxValue {
  bool enabled = true, default_checked = false;
  std::optional<bool> checked;
  size_t selection = 0;
  std::u16string text;
  std::vector<size_t> run_ends;
  bool value() const { return checked.value_or(default_checked); }
  std::string iso_date, full_date;
  std::string FullDate() const;
  std::string mapped_text;
  bool unwrapped = false;
  bool operator==(const WordCheckboxValue&) const = default;
};

struct WordCheckbox {
  WordCheckboxValue original, current;
  size_t source_block;
  bool fillable;
  std::shared_ptr<const WordFormChoices> choices;
  std::u16string name;
  bool calculate_on_exit = false;
  std::u16string help_text, status_text;
  std::optional<std::u16string> reference_result;
  bool CanFill(bool filling) const {
    return current.enabled && !(choices && choices->content_locked) && (filling ? fillable : choices && (choices->content_list || choices->checkbox_control));
  }
  bool Allows(const WordCheckboxValue& next, bool filling, bool from_mapping = false) const {
    if (choices) {
      if (!current.enabled || next.enabled != current.enabled ||
          next.default_checked != current.default_checked) return false;
      const bool writable = CanFill(filling) || (from_mapping && choices->mapping_group != SIZE_MAX);
      if (choices->text_input)
        return writable && (current.selection == next.selection ||
               (choices->content_list && next.selection <= choices->ItemCount())) && current.checked == next.checked &&
               choices->AcceptsText(current.text, next.text) &&
               (choices->input == WordFormChoices::Input::kText || next.text == current.text ||
                choices->FormatInput(choices->date_picker && !next.iso_date.empty() ?
                    std::u16string(next.iso_date.begin(), next.iso_date.end()) : next.text) == next.text);
      if (choices->dropdown)
        return writable && next.checked == current.checked && (next.selection < choices->ItemCount() ||
            (choices->mapping_group != SIZE_MAX && next.selection == choices->ItemCount()));
      return (!choices->checkbox_control || writable) && next.selection == current.selection && next.checked.has_value();
    }
    if (next.selection != current.selection) return false;
    if (!filling) return next.checked == current.checked;
    return fillable && current.enabled && next.checked.has_value() &&
           next.default_checked == current.default_checked && next.enabled == current.enabled;
  }
};

class OfficeDocument;
struct OfficeChart;

struct InlinePicture {
  std::string part;
  gfx::Size size;
  std::u16string description;
  size_t before_run = 0;
  gfx::RectF source{0, 0, 1, 1};
  enum class NoteRule { kNone, kSeparator, kContinuation };
  NoteRule note_rule = NoteRule::kNone;
  uint32_t rule_rgb = 0;
  std::shared_ptr<const WordMatrix> matrix;
  bool form_shading = false;
  std::optional<bool> checkbox;
  size_t checkbox_id = SIZE_MAX;
  std::shared_ptr<const WordFormChoices> form_choices;
  size_t form_selection = 0;
  int word_position = 0;
  struct Luminance { double brightness, contrast; };
  struct BiLevel { double threshold; bool operator==(const BiLevel&) const = default; };
  using Duotone = std::array<uint32_t, 2>;
  struct ColorChange { uint32_t from, to; bool use_alpha; };
  struct AlphaMod { float amount; };
  struct ColorReplacement { uint32_t rgb; };
  struct AlphaReplace { float amount; };
  struct AlphaBiLevel { double threshold; };
  struct Blur { float radius; bool grow; };
  using ColorEffect = std::variant<Luminance, Duotone, BiLevel, ColorChange, ColorReplacement, AlphaMod, AlphaReplace, AlphaBiLevel, Blur>;
  std::vector<ColorEffect> color_effects;
  int BlurOutset() const;
  std::shared_ptr<const OfficeChart> chart;
  std::shared_ptr<const OfficeDocument> diagram;
  gfx::Insets effect_extent;
  std::string svg_part;
  std::string word_chart_id, word_chart_type;
  float word_picture_rotation = 0;
  bool word_flip_x = false, word_flip_y = false;
};

struct FloatingPicture {
  enum class Wrap { kNone, kSquare, kTopBottom, kTight, kThrough };
  std::vector<gfx::PointF> contour;  // Fractions of the anchored drawing extent.
  struct Axis {
    std::string relative, align;
    int offset = 0;
  };
  InlinePicture image;
  std::string move_id;
  WordRelativeSize relative_size;
  Axis horizontal, vertical;
  bool layout_in_cell = false, allow_overlap = true;
  Wrap wrap = Wrap::kNone;
  std::string wrap_side;
  gfx::Insets distance;
  bool behind = false;
  unsigned order = 0;
  gfx::Rect Bounds(const WordSection& section, int64_t page_number, gfx::Rect column, int anchor_y, bool table_cell = false) const;
};

struct SlideLinearFill {
  enum class Mode { kBands, kGradient };
  Mode mode = Mode::kBands;
  std::vector<uint32_t> colors;
  int angle = 0;  // Clockwise degrees.
  int alpha = 100000;
};
struct SlideSolidFill { uint32_t rgb; int alpha; };
struct SlideFillAlpha { int alpha; std::optional<uint32_t> fallback_rgb; };
using SlideFillEdit = std::variant<uint32_t, SlideLinearFill, SlideSolidFill, SlideFillAlpha>;

struct SlideOutlineEdit {
  std::optional<uint32_t> color;
  std::optional<double> width;  // Slide DIPs.
  std::optional<std::string> dash;
  bool no_fill = false;
};

struct SlideGradient {
  std::vector<std::pair<float, uint32_t>> stops;
  double angle = 0;
  bool scaled = false;
  bool rotate_with_shape = true;
  enum class Path { kLinear, kCircle, kRectangle, kShape };
  Path path = Path::kLinear;
  gfx::RectF focus{.5f, .5f, 0, 0};
  gfx::RectF tile{0, 0, 1, 1};
  bool tile_flip_x = false, tile_flip_y = false;
};

struct DrawingLinePattern {
  enum class Dash { kSolid, kDot, kDash, kLongDash, kDashDot, kLongDashDot, kLongDashDotDot, kSystemDash, kSystemDot, kSystemDashDot, kSystemDashDotDot };
  Dash preset = Dash::kSolid;
  std::vector<float> ScaledIntervals(float width) const;
  enum class Join { kDefault, kRound, kBevel, kMiter };
  std::vector<float> intervals;  // Alternating lengths in units of the line width.
  Join join = Join::kDefault;
  float miter = 4;
  enum class Compound { kSingle, kDouble, kThickThin, kThinThick, kTriple };
  Compound compound = Compound::kSingle;
};

struct WordTextOutline {
  std::shared_ptr<const SlideGradient> gradient;
  DrawingLinePattern dash;
  std::shared_ptr<const ooxml::Node> source;
};

enum class TextOverflow { kClip, kEllipsis, kOverflow };

struct OfficeChart {
  std::string chart_type;  // Chart family recorded by the OOXML reader.
  struct ChartView3D { int rotation_x, rotation_y, depth, height, perspective; };
  struct BarView : ChartView3D { int gap; bool series_in_depth; };
  std::optional<BarView> bar_view;
  struct SeriesView3D : ChartView3D { int gap = 150; bool reverse_series = false, ribbon = false; };
  std::optional<SeriesView3D> series_view;
  std::optional<int> pie_elevation;
  std::string embedded_workbook;
  using Reference = std::optional<SheetCommand::RangeArgument>;
  Reference title_source;
  bool automatic_title = false;
  struct TextRun {
    size_t first, end;
    std::string family;
    int pixels;
    bool bold, italic, range_field;
    uint32_t color;
  };
  struct TextStyle {
    std::string family;
    int pixels = 0;
    bool bold = false, italic = false;
    uint32_t color = 0;
    float rotation = 0;
    std::optional<TextOverflow> overflow;
    std::shared_ptr<const std::vector<TextRun>> runs;
  };
  struct Stroke {
    bool visible = true;
    float width = 1;
    uint32_t color = 0xff808080;
    DrawingLinePattern dash;
  };
  enum class StockPrice { kOpen, kHigh, kLow, kClose };
  struct Stock {
    Stroke range_line;
    struct Body { uint32_t fill; Stroke outline; };
    std::array<Body, 2> bodies{};  // Down, up.
    bool has_bodies = false;
    int gap = 150;
  };
  struct DataTable {
    bool horizontal, vertical, outline, keys;
    TextStyle text;
    Stroke border;
    std::optional<uint32_t> fill;
  };
  struct Histogram {
    std::optional<double> width, underflow, overflow;
    std::optional<int> count;
    bool closed_left = false;
    std::vector<std::optional<double>> cached_samples;
  };
  struct Pareto {
    std::vector<std::u16string> categories;
    std::vector<std::optional<double>> samples;
  };
  struct BoxPlot {
    struct Distribution {
      double low, first_quartile, median, third_quartile, high, mean;
      std::vector<double> points;
    };
    bool inclusive = false, outliers = true, inner_points = false, mean_marker = true, mean_line = false;
    std::vector<Distribution> boxes;
    std::shared_ptr<const std::vector<std::optional<double>>> cached_values;
    std::shared_ptr<const std::vector<std::u16string>> cached_labels;
  };
  struct Hierarchy {
    bool sunburst = false;
    enum ParentLabels { kNone, kBanner, kOverlapping };
    ParentLabels labels = kBanner;
    std::array<uint32_t, 6> colors{0xff4472c4, 0xffed7d31, 0xffa5a5a5, 0xffffc000, 0xff5b9bd5, 0xff70ad47};
  };
  std::optional<Hierarchy> hierarchy;
  struct Surface {
    bool wireframe = false;
    bool reverse_series = false;
    std::optional<ChartView3D> camera;
    std::array<uint32_t, 6> palette{};
    std::map<unsigned, uint32_t> band_colors;
  };
  std::optional<Surface> surface;
  bool funnel = false;
  std::vector<BoxPlot> box_plots;
  void UpdateBoxPlot(size_t series_index, std::map<std::u16string, size_t>& categories_by_name, const std::vector<std::u16string>& labels, const std::vector<std::optional<double>>& samples);
  std::shared_ptr<const Pareto> pareto;
  bool UpdatePareto(const std::vector<std::u16string>& labels, const std::vector<std::optional<double>>& samples);
  std::optional<Histogram> histogram;
  bool BinHistogram(const std::vector<std::optional<double>>& samples);
  std::optional<DataTable> data_table;
  std::optional<Stock> stock;
  bool rounded_corners = false;
  std::optional<uint32_t> chart_fill, plot_fill;
  std::shared_ptr<const SlideGradient> chart_gradient, plot_gradient;
  std::optional<Stroke> chart_border, plot_border;
  Stroke category_axis_line, value_axis_line, category_grid_line, value_grid_line;
  std::array<std::optional<Stroke>, 2> minor_value_grid, minor_category_grid;
  TextStyle text_style, title_style, category_style, value_style;
  enum class Blanks { kGap, kSpan, kZero };
  Blanks blanks = Blanks::kGap;
  bool na_as_blank = false;
  bool visible_only = true, category_grid = false, source_linked = true, date1904 = false;
  std::string axis_format, category_format;
  bool category_source_linked = true;
  bool default_categories = false;

  struct ManualLayout {
    struct Dimension { std::optional<double> value; bool edge = false; };
    Dimension x, y, w, h;
    bool inner = false;
  };
  struct DataLabel {
    std::string icon_part, icon_source;
    bool show_leader_lines = false, show_range = false;
    // Cached DrawingML CELLRANGE fields inside custom_text.
    std::vector<std::pair<size_t, size_t>> range_fields;
    Stroke leader_line;
    std::optional<ManualLayout> layout;
    bool value = false, category = false, series = false, percent = false, deleted = false, bubble_size = false, legend_key = false;
    std::u16string separator = u", ";
    std::string format, position;
    bool source_linked = false;
    std::optional<std::u16string> custom_text;
    Reference text_source;
    std::optional<TextStyle> style;
    std::optional<uint32_t> fill;
  };
  struct AxisTitle {
    std::u16string text;
    Reference source;
    TextStyle style;
    std::optional<ManualLayout> layout;
    bool overlay = false;
  };
  struct AxisDisplay {
    std::optional<AxisTitle> title, unit_label;
    double display_unit = 1.;
    bool hidden = false;
    unsigned label_interval = 1, tick_interval = 1;
    bool explicit_label_interval = false;
    std::optional<double> label_offset_percent;
    std::string edge, crossing, labels, label_alignment;
    std::optional<bool> crosses_secondary;
    std::optional<double> crosses_at;
  };
  AxisDisplay category_display, value_display, secondary_category_display, secondary_value_display;

  struct DateAxis {
    enum Unit { kDays, kMonths, kYears };
    Unit base = kDays, major = kDays;
    std::optional<Unit> minor;
    std::optional<double> minor_step;
    bool automatic_base = true, automatic_major = true, source_linked = true;
    std::string format;
    std::optional<double> minimum, maximum, step;
    static bool Valid(double serial, bool date1904);
    double Coordinate(double serial, bool date1904) const;
    std::vector<double> Ticks(double first, double last, bool date1904) const;
  };
  std::array<std::optional<DateAxis>, 2> date_axes, automatic_date_axes;

  struct Series {
    std::u16string name;
    uint32_t rgb;
    size_t plot_group = 0;
    std::vector<double> waterfall_bases;
    std::set<size_t> waterfall_totals;
    bool UpdateWaterfallBases();
    std::optional<StockPrice> stock_price;
    std::vector<std::optional<double>> values;
    std::optional<DrawingShadow> shadow;
    bool smooth = false, marker = false, draw_line = true, marker_filled = true, marker_outlined = true;
    struct Trendline {
      enum class Curve { kPolynomial, kExponential, kLogarithmic, kPower };
      Curve curve = Curve::kPolynomial;
      bool Curved() const { return order > 1 || curve != Curve::kPolynomial; }
      struct Fit {
        bool log_x = false, log_y = false;
        std::array<long double, 7> coefficients{};
        long double origin = 0, scale = 1;
        double first = 0, last = 0;
        std::optional<double> r_squared;
        long double At(double x) const;
        std::array<long double, 7> Equation(int degree) const;
      };
      std::optional<Fit> Regression(const std::vector<std::pair<double, double>>& points, double low, double high) const;
      int period = 0, order = 1;
      std::optional<double> intercept;
      double forward = 0, backward = 0;
      bool equation = false, r_squared = false;
      std::string label_format;
      std::optional<std::u16string> label_text;
      Reference label_source;
      std::optional<ManualLayout> label_layout;
      std::optional<TextStyle> label_style;
      Stroke line;
    };
    std::vector<Trendline> trendlines;
    struct ErrorBar {
      bool x_axis, percentage, plus, minus, caps;
      double amount;
      Stroke line;
      bool custom = false;
      struct Direction {
        Reference source;
        std::vector<std::optional<double>> values;
      };
      Direction positive, negative;
      enum class Statistic { kNone, kDeviation, kStandardError };
      Statistic statistic = Statistic::kNone;
      struct Sample {
        size_t count = 0;
        double mean = 0, squares = 0;
        void Add(double value) {
          const double difference = value - mean;
          mean += difference / ++count;
          squares += difference * (value - mean);
        }
      };
      std::optional<double> Delta(double value, size_t point, bool upper, const Sample& sample) const {
        if (!(upper ? plus : minus)) return {};
        if (statistic != Statistic::kNone) {
          if (sample.count < 2) return {};
          const double deviation = std::sqrt(sample.squares / (sample.count - 1));
          const double result = statistic == Statistic::kDeviation ? amount * deviation : deviation / std::sqrt(sample.count);
          return std::isfinite(result) ? std::optional(result) : std::nullopt;
        }
        if (!custom) return percentage ? std::abs(value) * (amount / 100.) : amount;
        const auto& deltas = upper ? positive.values : negative.values;
        return point < deltas.size() && deltas[point] && *deltas[point] >= 0 ? deltas[point] : std::nullopt;
      }
    };
    std::vector<ErrorBar> error_bars;
    std::optional<uint32_t> radar_outline;
    DrawingLinePattern line_dash;
    float line_width = 1, marker_outline_width = 1;
    uint32_t marker_fill = 0xff000000, marker_outline = 0xff000000;
    std::string marker_symbol;
    int marker_size = 6;
    Reference category_levels_source;
    bool levels_vertical = true;
    enum class FillSource { kAutomatic, kRgb, kTheme, kNone, kOther };
    std::shared_ptr<const SlideGradient> gradient;
    std::shared_ptr<const WordShading> pattern;
    struct PaintSource {
      FillSource kind = FillSource::kAutomatic;
      std::optional<double> alpha;
    };
    std::map<size_t, PaintSource> point_paints;
    std::optional<double> fill_alpha;
    FillSource fill_source = FillSource::kAutomatic;
    std::string fill_theme;
    std::optional<uint32_t> series_id;  // DrawingML c:idx, independent of display order.
    Reference name_source, category_source, value_source, x_source, bubble_source;
    // Resolve against the embedded workbook on demand, without unpacking it on slide open.
    std::string embedded_value_formula, embedded_category_formula, embedded_name_formula;
    bool literal_values = false;
    std::vector<std::optional<double>> x_values, bubble_sizes;
    Reference label_range;
    std::map<size_t, std::u16string> range_labels;
    DataLabel labels;
    std::map<size_t, DataLabel> point_labels;
    std::vector<uint32_t> slice_colors;
    std::vector<unsigned> slice_explosion;
    double SliceOffset(size_t index) const {
      return index < slice_explosion.size() ? slice_explosion[index] / 100. : 0.;
    }
    enum class BarShape { kBox, kCylinder, kCone };
    BarShape bar_shape = BarShape::kBox;
    std::optional<Stroke> bar_outline;
    struct BarPoint {
      std::optional<Stroke> outline;
      std::optional<uint32_t> fill;
      std::shared_ptr<const SlideGradient> gradient;
      std::optional<WordShading> pattern;
      std::optional<bool> invert;
    };
    std::map<size_t, BarPoint> bar_points;
    bool invert_negative = false;
    uint32_t negative_fill = 0xffffffff;
    const WordShading* PointPattern(size_t index, double value = 0) const {
      auto point = bar_points.find(index);
      bool invert = invert_negative;
      if (point != bar_points.end()) {
        if (point->second.pattern) return &*point->second.pattern;
        if (point->second.fill || point->second.gradient) return nullptr;
        invert = point->second.invert.value_or(invert);
      }
      return value < 0 && invert ? nullptr : pattern.get();
    }
    const SlideGradient* PointGradient(size_t index, double value = 0) const {
      auto point = bar_points.find(index);
      bool invert = invert_negative;
      if (point != bar_points.end()) {
        if (point->second.gradient) return point->second.gradient.get();
        if (point->second.fill || point->second.pattern) return nullptr;
        invert = point->second.invert.value_or(invert);
      }
      return value < 0 && invert ? nullptr : gradient.get();
    }
    uint32_t BarColor(size_t index, double value) const {
      auto point = bar_points.find(index);
      bool invert = invert_negative;
      if (point != bar_points.end()) {
        if (point->second.gradient) return point->second.gradient->stops.front().second;
        if (point->second.fill) return *point->second.fill;
        if (point->second.pattern) return point->second.pattern->foreground;
        invert = point->second.invert.value_or(invert);
      }
      if (value < 0 && invert) return negative_fill;
      return index < slice_colors.size() ? slice_colors[index] : rgb;
    }
    std::set<size_t> nonnumeric, cached_na_blanks;
    std::string source_format;
    std::map<size_t, std::string> point_formats;
  };
  std::vector<Series> series;
  std::vector<std::u16string> categories;
  size_t category_axis_count = 0;
  // Outer category levels on primary and secondary axes. Each index starts a group.
  using CategoryGroups = std::vector<std::map<size_t, std::u16string>>;
  std::array<CategoryGroups, 2> category_groups;
  std::u16string title, description;
  enum class LegendPosition { kLeft, kRight, kTop, kBottom, kTopRight };
  std::optional<ManualLayout> legend_layout, plot_layout, title_layout;
  std::string title_alignment = "center";
  bool uniform_title_alignment = true, can_set_title_alignment = false;
  TextStyle legend_style;
  std::map<size_t, TextStyle> legend_entry_styles;
  std::set<size_t> hidden_legend_entries;
  LegendPosition legend_position = LegendPosition::kRight;
  bool legend_overlay = false, title_overlay = false;
  bool show_labels_outside_axis = false;
  bool reverse_categories = false, reverse_values = false, legend = false, grid = false;
  bool can_set_category_icons = false, can_format_slide_chart = false, can_edit_slide_chart_title = false;
  bool can_edit_chart_values = false;
  bool pie = false, scatter = false, bubble = false, bubble_width = false, negative_bubbles = false;
  enum class Radar { kNone, kStandard, kMarker, kFilled };
  Radar radar = Radar::kNone;
  int bubble_scale = 100;
  struct PieSplit {
    bool bar = false;
    std::string type;
    std::optional<double> threshold;
    std::set<size_t> points;
    int size = 75, gap = 100;
    std::optional<Stroke> connectors;
  };
  std::optional<PieSplit> pie_split;
  int first_slice_angle = 0, hole_percent = 0;
  bool line = false, vertical = false, between_categories = true;
  enum class Tick { kNone, kIn, kOut, kCross };
  Tick category_tick = Tick::kNone, value_tick = Tick::kNone;
  Tick minor_tick = Tick::kNone;
  enum class Grouping { kClustered, kStacked, kPercentStacked };
  struct PlotGroup {
    std::string category_axis, value_axis;
    bool line, secondary;
    Grouping grouping;
    int gap, overlap;
    bool area = false, scatter = false;
    std::optional<Stroke> drop_lines;
    std::optional<Stock> line_bars;
  };
  std::vector<PlotGroup> groups;
  struct SecondaryAxis {
    Stroke line, category_line, value_grid, category_grid;
    Tick minor_tick = Tick::kNone;
    Tick tick = Tick::kNone, category_tick = Tick::kNone;
    TextStyle style, category_style;
    std::optional<double> minimum, maximum, major_unit, minor_unit, log_base;
    std::string format;
    bool reversed = false, source_linked = true;
  };
  std::optional<SecondaryAxis> secondary_axis;
  struct ScatterAxis {
    std::optional<double> minimum, maximum, major_unit, minor_unit, log_base;
    std::string format;
    Tick minor_tick = Tick::kNone;
    bool reversed = false, shares_categories = false;
  };
  std::array<std::optional<ScatterAxis>, 2> scatter_axes;
  bool secondary_reverse_categories = false;
  Grouping grouping = Grouping::kClustered;
  std::optional<double> minimum, maximum, major_unit, minor_unit, log_base;
};

struct SlidePictureFill {
  std::optional<InlinePicture> picture;
  gfx::Point picture_origin;
  struct Tile {
    float scale_x, scale_y, align_x, align_y, offset_x, offset_y;
    bool mirror_x, mirror_y;
  };
  std::optional<Tile> tile;
};

using SlideAdjustments = std::map<std::string, int, std::less<>>;

struct SlideGeometry {
  enum class Kind { kRectangle, kRoundedRectangle, kEllipse, kLine, kTriangle, kDiamond, kRightArrow, kLeftArrow, kUpArrow, kDownArrow, kLeftRightArrow,
                    kSun, kStar5, kHexagon, kParallelogram, kTrapezoid, kChevron, kDelay, kTerminator, kFlowDocument, kFlowMultidocument, kFlowDisk, kPredefinedProcess, kInputOutput, kPie, kCallout, kActionNext, kActionPrevious, kActionHome };
  static std::array<SkPoint, 10> StarPoints(float width, float height, float adjustment);
  Kind kind;
  gfx::Size size;
  int shape;
  std::optional<uint32_t> fill, stroke;
  double stroke_width;
  struct LineEnd {
    enum Kind { kNone, kTriangle, kStealth, kDiamond, kOval, kArrow };
    Kind kind = kNone;
    float width = 3, length = 3;
  };
  LineEnd head, tail;
  using Dash = DrawingLinePattern::Dash;
  using DashPattern = DrawingLinePattern;
  DashPattern dash;
  float adjustment = .5f, head_adjustment = .5f;
  gfx::SizeF local_size;
  SlideGradient gradient;
  SlideGradient stroke_gradient;
  std::shared_ptr<const SlideGradient> group_gradient;
  gfx::SizeF group_extent;
  gfx::Transform group_to_local;
  std::optional<WordShading> pattern_fill;
  struct Path { SkPath contour; bool fill, stroke; float shade = 0; };
  std::vector<Path> paths;
  struct Handle {
    std::vector<gfx::PointF> positions;  // Fractions of the local extent.
    std::function<SlideAdjustments(size_t, const SlideAdjustments&, gfx::PointF)> adjustment_at;
    using State = std::pair<std::vector<gfx::PointF>, std::vector<Path>>;
    std::function<State(const SlideAdjustments&)> evaluate;
  };
  std::optional<Handle> handle;
  std::shared_ptr<const OfficeChart> chart;
  std::shared_ptr<const SlidePictureFill> picture_fill;
  float corner = .16667f;
  std::optional<DrawingShadow> shadow, inner_shadow, glow;
  std::optional<DrawingReflection> reflection;
  std::optional<uint32_t> contour_color;
  struct Surface {
    float bevel_width = 0, bevel_height = 0;
    float back_width = 0, back_height = 0;
    std::string front_preset, back_preset;
    float diffuse = 1, specular = 0, contrast = 1;
    float depth_x = 0, depth_y = 0;
    std::array<double, 3> perspective{0, 0, 0};  // Contributions of x, y and back-plane depth to homogeneous w.
    std::array<double, 4> front_matrix{1, 0, 0, 1};
    float light_x = 0, light_y = -1;
    std::optional<uint32_t> side_color;
  };
  std::optional<Surface> surface;
  float contour_width = 0;
  enum class ConnectorRoute { kStraight, kBent2, kBent4, kBent5, kCurved2, kCurved3, kCurved4, kCurved5 };
  ConnectorRoute route = ConnectorRoute::kStraight;
  bool group_frame = false, bent_connector = false, use_slide_background = false;
  float soft_edge = 0;
  float third_adjustment = .5f;
  size_t ConnectorHandleCount() const {
    if (route == ConnectorRoute::kBent5 || route == ConnectorRoute::kCurved5) return 3;
    if (route == ConnectorRoute::kBent4 || route == ConnectorRoute::kCurved4) return 2;
    return bent_connector || route == ConnectorRoute::kCurved3 ? 1 : 0;
  }
};

struct CellBrush;
struct SlideCellStyle {
  int frame_shape = -1;
  struct Edge {
    std::optional<uint32_t> color = 0xffcccccc;
    float width = 1;
    SlideGeometry::DashPattern dash;
    std::shared_ptr<const SlideGradient> gradient;
  };
  std::optional<uint32_t> fill;
  std::shared_ptr<const CellBrush> brush;
  std::shared_ptr<const SlidePictureFill> picture;
  // Left, right, top, bottom, top-left to bottom-right, bottom-left to top-right.
  std::array<Edge, 6> edges = {Edge{}, Edge{}, Edge{}, Edge{}, Edge{std::nullopt}, Edge{std::nullopt}};
};

struct SlideBackground {
  uint32_t base_color = 0xffffffff;
  SlideGradient gradient;
  SlidePictureFill image;
  std::optional<WordShading> pattern;
};

struct SlideAction {
  int shape;
  gfx::Size size;
  std::string target;
  std::u16string name, tooltip;
  std::string hover_target;
};

enum class SlideVideoAction { kPlay, kPlayFrom, kPause, kResume, kStop, kTogglePause };

struct SlideVideoClip {
  std::string part;
  base::TimeDelta start, trim_end;
  float volume = 1.f;
  bool full_screen = false, audio_only = false, narration = false;
};

struct SlidePicture {
  InlinePicture image;
  int shape;
  bool gif = false;
  std::shared_ptr<const SlideGeometry> mask;
  gfx::Size frame_size;
  gfx::Point picture_origin;
  std::optional<SlidePictureFill::Tile> tile;
  float soft_edge = 0;
  std::optional<uint32_t> stroke;
  float stroke_width = 1;
  DrawingLinePattern dash;
  std::optional<DrawingShadow> shadow;
  SlideVideoClip video;
  std::optional<DrawingShadow> inner_shadow, glow;
  std::optional<DrawingReflection> reflection;
};

struct WordPositionTab {
  enum class Alignment { kLeft, kCenter, kRight };
  size_t before_run;
  Alignment alignment;
  bool relative_to_indent;
  size_t before_picture = 0;
  ParagraphFormat::TabStop::Leader leader = ParagraphFormat::TabStop::Leader::kNone;
  bool operator==(const WordPositionTab&) const = default;
};

using CellEdges = std::array<CellBorder, 4>;  // Left, right, top, bottom.

// Geometry of the enclosing grid cell for a nested Word table. Several
// tables in the same cell share it, including when the cell has no paragraph.
enum class WordTableAlignment { kStart, kCenter, kEnd };
int WordTableOrigin(int available, int width, int indent, bool rtl, WordTableAlignment alignment);

struct WordTableCell {
  WordTableAlignment alignment = WordTableAlignment::kStart;
  std::shared_ptr<const WordTableCell> parent;
  int first = 0, last = 1, total = 1, natural_twips = 0;
  int width = 0, percent = 0, indent = 0, leading = 0, trailing = 0;
  bool rtl = false;
  static int TableWidth(int available, int natural_twips, int width, int percent);
  gfx::Rect Bounds(int column_width) const;
};

struct Block : ParagraphFormat {
  std::u16string paragraph_number;
  std::shared_ptr<const WordListNumber> list_number;
  WordGrid word_grid;
  bool HangsPunctuation() const {
    return hang_punctuation && !word_grid.contain_punctuation;
  }
  ParagraphPatch paragraph_patch;
  std::vector<WordPositionTab> position_tabs;
  bool merge_covered = false;
  size_t cell_style = 0;
  struct ReadingStyle {
    size_t font;
    std::string alignment;
  };
  std::optional<ReadingStyle> reading_style;
  std::optional<size_t> original_cell_style;
  bool copied_cell_style = false;  // Serialize this cell using the copied source XF as its base.
  std::u16string formula_text;
  // Ordinary formulas expose their expression to the editor and their value to readers.
  std::optional<std::u16string> original_formula_value;
  bool HasStoredFormula() const {
    return (runs.empty() || !runs.front().input_type) && sheet_value == SheetValue::kFormula && (!original_formula_value || runs == original);
  }
  std::u16string CellValueText() const {
    return original_formula_value && runs == original ? *original_formula_value : Text();
  }
  std::optional<unsigned> shared_formula_id;
  bool boolean_cell = false;
  bool IsBooleanValue() const {
    if (!runs.empty() && runs.front().input_type) return runs.front().input_type == CellInputType::kBoolean;
    return boolean_cell && (!original_formula_value || HasStoredFormula());
  }
  bool date_cache = false;
  bool numeric_cache = false;
  bool error_cache = false;
  bool string_cache = false;
  bool formula_cache = false;
  bool calculate_always = false;
  SheetValue sheet_value = SheetValue::kOther;
  std::optional<SheetFormula> sheet_formula;
  std::string original_alignment;
  size_t source_index = 0;
  size_t section = 0;
  int row = -1;
  int column = -1;
  std::u16string caption;
  bool cell_image = false;
  bool permission_range = false, permission_text_only = false;
  bool editable = true;
  bool editable_with_range_password = false;
  // Drawing-only restrictions prohibit inline text edits but allow replacing
  // an entire header/footer binding after explicit confirmation.
  bool replaceable_story_drawing = false;
  std::shared_ptr<const WordTablePosition> table_position;
  std::optional<WordShading> cell_fill;
  std::optional<uint32_t> edited_cell_fill;
  uint32_t ParagraphPaper() const { return paragraph_fill ? paragraph_fill->background : cell_fill ? cell_fill->background : page_rgb; }
  std::vector<InlinePicture> pictures;
  std::vector<FloatingPicture> floating_pictures;
  size_t float_anchor = 0;
  bool starts_footnote = false;
  bool endnote_paragraph = false;
  bool IsWordCommentParagraph() const {
    return !floating_text && !endnote_paragraph && (body_paragraph || table_id >= 0 || inserted_table);
  }
  std::optional<std::pair<size_t, size_t>> note_address;  // Word note ID and paragraph offset.
  int endnote_owner = 0;  // w:id of the endnote containing this paragraph.
  bool body_paragraph = false;
  bool ends_section = false;
  uint64_t inserted_table = 0;
  CellEdges cell_edges;
  std::shared_ptr<const CellEdges> perimeter_edges;
  bool rtl_table = false;
  int cell_spacing = 0;
  gfx::Insets cell_margins;
  bool SameParagraphSource(const Block& other) const;
  bool table_depth_set = false;
  std::shared_ptr<const WordTableCell> table_container;
  int grid_span = 1;
  int grid_start = 0;
  int grid_end = 0;
  int grid_total = 0;
  int table_columns = 0;
  int table_width = 0;
  int table_percent = 0;
  bool fixed_table_layout = false;
  bool hide_cell_mark = false;
  // For AutoFit, zero requests the width of the complete unbroken cell text.
  std::optional<int> nowrap_width;
  int cell_preferred_width = 0, cell_preferred_percent = 0;
  int table_indent = 0;
  WordTableAlignment table_alignment = WordTableAlignment::kStart;
  bool cell_fit_text = false;
  int table_id = -1;
  size_t formula_table = 0;
  int formula_row = 0;
  bool repeat_header = false;
  bool keep_row = false;
  int row_min_height = 0;
  int row_exact_height = 0;
  bool merge_ends_exact = false;
  int merge_end_row = -1;
  std::optional<size_t> merge_anchor;
  enum class CellAlignment { kTop, kCenter, kBottom };
  CellAlignment cell_alignment = CellAlignment::kTop;
  std::optional<CellAlignment> edited_cell_alignment;
  CellAlignment EffectiveCellAlignment() const { return edited_cell_alignment.value_or(cell_alignment); }
  enum class CellDirection { kHorizontal, kDown, kUp, kDownLeftToRight };
  bool rotate_cell_east_asian = false;
  CellDirection cell_direction = CellDirection::kHorizontal;
  std::vector<WordPolygon> polygons;
  bool floating_text = false;
  std::optional<std::pair<unsigned, unsigned>> linked_textbox;
  std::optional<bool> shape_horizontal_overflow;
  bool autofit_text_box = false;
  std::optional<TextOverflow> slide_vertical_overflow;
  TextOverflow shape_overflow = TextOverflow::kOverflow;
  bool bottom_anchor = false, center_anchor = false;
  WordShapeAnchor shape_anchor;
  bool continues_paragraph = false;
  std::optional<std::vector<size_t>> fragment_hyphens;
  bool slide_table_cell = false;
  bool slide_fixed = false;
  bool wrap_text_in_shape = true;
  bool fit_shape_to_text = false, lock_shape_aspect = false;
  std::optional<bool> slide_rtl;
  int slide_shape_link = -1, slide_shape_hover = -1;
  std::string slide_font_alignment;
  bool slide_compatible_spacing = false;
  bool slide_anchor_center = false;
  bool slide_upright = false;
  struct TextWarp {
    enum class Shape { kArchUp, kArchDown, kArchUpPour, kArchDownPour, kCircle, kWave1, kWave2, kWave4, kCurveUp, kCurveDown };
    Shape shape;
    int adjust, phase;
    bool full_height = false;
  };
  std::optional<TextWarp> slide_warp;
  float slide_text_rotation = 0;
  int slide_columns = 1, slide_column_gap = 0;
  bool slide_rtl_columns = false;
  std::optional<uint32_t> slide_bullet_color;
  int slide_bullet_pixels = 0;
  double slide_bullet_scale = 1;
  std::optional<InlinePicture> slide_bullet_image;
  std::shared_ptr<const WordPictureBullet> word_bullet_image;
  bool HasWordMarker() const { return word_bullet_image || !list_marker.text.empty(); }
  enum class TextDirection { kHorizontal, kClockwise, kCounterclockwise, kEastAsian, kWordArt, kWordArtRtl, kOther };
  TextDirection slide_direction = TextDirection::kHorizontal;
  bool StackedWordArt() const {
    return slide_direction == TextDirection::kWordArt || slide_direction == TextDirection::kWordArtRtl;
  }
  gfx::Insets slide_insets = gfx::Insets::VH(5, 10);
  double slide_font_scale = 1;
  std::optional<double> diagram_minimum_scale;
  std::optional<double> normal_autofit_scale;
  double slide_line_reduction = 0;
  struct SlideSpacing {
    double value = 0;
    bool percent = false;
  };
  SlideSpacing slide_before, slide_after;
  bool slide_edge_spacing = false;
  size_t slide_body = 0;
  std::string slide_numbering;
  int slide_start = 1;
  bool slide_restart = false;
  int shape = -1;
  gfx::Rect bounds;
  std::vector<std::string> link_targets;
  std::map<int, std::u16string> link_tips;
  bool has_inline_text = false;
  bool UsesInlineLayout() const { return has_inline_text || !pictures.empty(); }
  struct ControlEnd { size_t after_origin; Run style; };
  std::vector<ControlEnd> control_ends;
  // Indexed by original OOXML leaf. Adjacent runs can share the same inherited style.
  struct WordRunBase {
    std::shared_ptr<const Run> style;
    bool has_direct = false;
  };
  std::vector<WordRunBase> word_run_bases;
  std::vector<Run> original;
  std::vector<Run> runs;
  std::u16string Text() const;
  bool PreservesFieldRuns(base::span<const Run> updated) const;
  std::vector<Run> RunsWithText(gfx::Range before, gfx::Range after, std::u16string_view text,
                                const CharacterFormat* typing = nullptr) const;
  const Run& TypingAt(size_t offset) const;
  const Run& CaretStyleAt(size_t offset) const;
};

// Consecutive paragraphs can belong to the same cell after Enter or a multiline paste.
struct WordTableEdit {
  size_t after_paragraph;
  std::vector<Block> paragraphs;
};

struct WordParagraphEdit {
  std::string alignment;
  ParagraphPatch properties;
  bool bidi;
  std::shared_ptr<const WordCellMarkFormat> cell_mark_format;
};

struct BlockEdit {
  std::optional<uint32_t> cell_fill;
  std::optional<Block::CellAlignment> cell_alignment;
  std::optional<std::pair<size_t, CellAddress>> new_cell;
  std::optional<gfx::Size> slide_size;
  std::optional<int> slide_font_scale;
  bool refresh_cache = false;
  Calculation refreshed_cache;
  std::vector<WordTableEdit> tables;
  std::optional<SheetFormula> sheet_formula;
  std::vector<Run> runs;
  // Each split paragraph can have its own direct properties and writing direction.
  std::vector<WordParagraphEdit> paragraphs;
};
using ParagraphEdits = std::map<size_t, BlockEdit>;
// A new header/footer is based on the visible source, including when the
// section already has an inactive first-page reference.
struct StorySetup {
  size_t section = 0;
  bool header = false;
  std::string kind;
  std::string source;
  std::string previous;
  bool enable_first = false;
  std::string companion;
  std::string previous_companion;
};

struct ScriptStories {
  bool enable_even_headers = false;
  std::vector<std::pair<std::string, StorySetup>> bindings;
  std::map<std::string, std::vector<Block>> parts;
};

using ScriptCells = std::map<std::pair<size_t, CellAddress>, std::optional<Block>>;
struct ScriptWordEdits {
  ScriptStories stories;
  std::map<size_t, PageGeometry> pages;
  // Keyed by the original paragraph index, in final document order.
  std::map<size_t, std::vector<Block>> inserted;
};

enum class SheetAxis { kRow, kColumn };
struct SheetTrack {
  size_t sheet;
  SheetAxis axis;
  int index;  // Rows start at 1, columns at 0, as in CellAddress.
  auto operator<=>(const SheetTrack&) const = default;
  CellRange Range() const {
    return axis == SheetAxis::kRow ? CellRange{{index, 0}, {index, 16383}} :
                                    CellRange{{1, index}, {1048576, index}};
  }
};

// Stable paragraph indices for a rotation of two adjacent chapter ranges.
struct WordChapterCut {
  size_t first, middle, end;  // SIZE_MAX denotes the end of the body.
};

struct TocUpdate {
  bool entire = false;
  std::vector<std::u16string> pages;
  std::map<std::pair<size_t, size_t>, std::u16string> page_results, contents_entry_pages;
};

enum class CellFormatCommand {
  kBold, kItalic, kUnderline, kLeft, kCenter, kRight, kTop, kMiddle, kBottom,
  kWrap, kGeneral, kPercent, kDecimal, kDate, kFont, kFontColor, kFill, kCurrency, kIncreaseDecimals, kDecreaseDecimals
};

struct CellFontEdit {
  std::optional<bool> bold, italic;
  std::optional<SheetUnderline> underline;
  std::string family;
  std::optional<double> points;
  std::optional<SheetPaint> color;
  auto operator<=>(const CellFontEdit&) const = default;
};

struct CellStyleEdit {
  size_t original;
  std::optional<int> number;
  CellFontEdit font;
  std::optional<bool> wrap;
  std::optional<SheetPaint> fill;
  std::string horizontal, vertical;
  std::optional<bool> quote_prefix;
  auto operator<=>(const CellStyleEdit&) const = default;
};

struct SheetValueFilter {
  size_t sheet;
  CellAddress header;
  std::optional<std::u16string> value;  // Missing clears the column. A value toggles membership, including blanks.
  bool reapply = false;
  std::optional<int> pivot_item;  // -1 selects every member.
  struct PivotSelection { std::string part; int field; std::set<int> items; };
  std::u16string pivot_all, pivot_multiple;
  bool reapply_sort = false;
  struct Color { bool fill; std::optional<uint32_t> rgb; };
  std::optional<Color> color;
  std::string table_part;
  bool worksheet_only = false;
  std::optional<std::vector<std::u16string>> exact_values;
  std::vector<std::pair<int, bool>> sort_columns;
  std::optional<PivotSelection> pivot_selection;
  // Hidden rows attributed to saved criteria before pending edits are serialized.
  std::optional<std::vector<int>> previously_filtered_rows;
  struct Custom { std::string comparison; std::u16string value; };
  std::vector<Custom> comparisons;
  bool match_all = false;
  struct Rank { bool top; int count; bool percent; };
  std::optional<Rank> rank;
};

struct WordRevision {
  enum Kind { kInsert, kDelete, kRunFormat, kParagraphFormat, kInsertRow, kDeleteRow, kInsertCell, kDeleteCell, kCellMerge, kSectionFormat };
  Kind kind;
  std::string id;
  std::u16string author, excerpt;
  size_t block = SIZE_MAX, first_run = 0, end_run = 0;
};

bool InsertWordGridTrack(std::vector<int>& widths, int position, int donor);

struct WordTableResize {
  enum class Kind { kAppendRow, kAppendColumn, kRepeatHeaders, kDeleteRow, kDeleteColumn, kColumnWidth, kAlignment, kMerge, kUnmerge };
  Kind kind;
  size_t anchor;  // Paragraph position in the document with pending text edits applied.
  int rows;
  int columns;
  int header_rows = 0;
  std::vector<Block> cells;
  int row_position = -1, donor_row = -1;  // For insertion relative to a captured row.
  int delete_index = -1;
  int width_column = -1, width_twips = 0;
  int column_position = -1, donor_column = -1;
  std::string alignment;
  gfx::Rect cell_rect;  // Logical columns and rows, both zero-based.
};

struct WordRevisionDecision {
  WordRevision::Kind kind;
  std::string id;
  bool accept;
};

enum class NoteKind { kFootnote, kEndnote, kSpeaker };
struct NoteKey {
  NoteKind kind;
  size_t id;  // Slide index or Word note ID.
  size_t paragraph = 0;
  auto operator<=>(const NoteKey&) const = default;
};

struct ChartLegendText { size_t index; std::optional<bool> bold; std::optional<uint32_t> color; };

struct ChartLabelPatch {
  std::optional<bool> value, percentage, category;
  std::optional<std::string> position, separator, number_format;
};

struct ChartDetailEdit {
  // An absent series denotes labels shared by the entire chart group.
  std::optional<uint32_t> series;
  size_t point = 0;
  std::optional<int> explosion;
  ChartLabelPatch labels;
};

struct ChartPresentation {
  std::optional<std::string> title, legend_position;
  std::optional<bool> legend_visible;
  std::optional<int> first_slice_angle;
  std::vector<ChartDetailEdit> details;
};

struct WordChartData {
  struct Series { std::string name; std::vector<double> values; };
  std::vector<std::string> categories;
  std::vector<Series> series;
};

// Numeric drawing IDs come from wp:docPr; pending IDs exist only within one script.
struct WordBookmarkEdit {
  size_t paragraph;
  gfx::Range range;
};

struct WordThreadEdit {
  bool remove = false;
  std::optional<std::u16string> text;
  std::optional<bool> bold;
  std::optional<uint32_t> rgb;
  std::set<std::string> deleted_replies;
  std::map<std::string, std::u16string> reply_texts;
  struct Reply { std::u16string text, author; };
  std::map<size_t, Reply> replies;
};

struct WordCommentEdit {
  WordBookmarkEdit anchor;
  std::u16string text;
  std::optional<bool> bold;
  std::optional<uint32_t> rgb;
  std::u16string author = u"crOffice";
  std::vector<WordThreadEdit::Reply> replies;
};

struct WordBodyEdit {
  size_t table_block = SIZE_MAX;
  std::string anchor_chart;
  bool after = true;
  std::vector<std::string> paragraphs;
  std::string chart_id, create_type;
  struct SeriesFill {
    size_t series;
    uint32_t rgb;
    std::optional<size_t> point;
    std::optional<uint32_t> original_id;
    std::optional<int> alpha;
    bool preserve_color = false;
  };
  std::optional<ChartLegendText> legend_text;
  std::optional<SeriesFill> fill;
  std::optional<uint32_t> point_series_id;  // Imported c:idx, including charts with empty series.
  std::map<std::pair<uint32_t, size_t>, double> point_values;
  std::optional<WordChartData> data;
  ChartPresentation presentation;
  std::map<size_t, std::string> category_icons;
  std::map<std::string, std::string> icon_pngs;
};

struct SlideTransformPermissions {
  gfx::Transform parent;
  double angle = 0;
  bool rotate = false, resize = false, lock_aspect = false, move = false;
};

struct SlideTransformEdit {
  int shape = -1;
  std::optional<int> rotation;  // DrawingML units, clockwise in parent space.
  std::optional<gfx::SizeF> size;  // Parent-space pixels, before orientation.
  gfx::Vector2dF offset_delta;
};

struct SlideTextBoxEdit {
  static constexpr uint32_t kPresetFill = 0x4472c4;
  int handle;
  size_t section;
  gfx::RectF bounds;
  std::u16string text;
  int rotation = 0;
  std::vector<Run> styled_runs;
  std::string preset;  // Empty for a transparent text box.
};

struct SlideChartEdit {
  size_t section;
  gfx::RectF bounds;
  std::string title;
  WordChartData data;
  size_t preceding_text_boxes;
  std::string type;
};

struct ChartSeriesFill {
  uint32_t id, rgb;
  std::optional<size_t> point;
  std::optional<int> alpha;
  bool preserve_color = false;
};

struct SlideTransitionSettings {
  std::string type = "none";
  int duration_ms = 500;
  bool advance_on_click = true;
  std::optional<uint32_t> advance_after_ms;
  bool operator==(const SlideTransitionSettings&) const = default;
  static bool CanSetType(std::string_view name);
};

// One authoring effect (possibly several playback behaviors), in sequence order.
struct SlideObjectAnimation {
  SlideObjectAnimation();
  SlideObjectAnimation(const SlideObjectAnimation&);
  SlideObjectAnimation& operator=(const SlideObjectAnimation&);
  ~SlideObjectAnimation();
  bool operator==(const SlideObjectAnimation&) const = default;
  std::string id, effect = "unknown", start = "onClick", direction = "left";
  std::string sequence = "main";
  int region = 0, shape = -1, trigger_shape = -1, duration_ms = 0, delay_ms = 0;
  std::string by = "object", copy_source;
  // Native units keep OOXML angles, percentages and repeat counts exact.
  int rotation_units = 5400000, scale_units = 120000, repeats_milli = 1000;
  bool auto_reverse = false, animate_background = false, editable = false;
};
struct SlideObjectEdits {
  std::map<size_t, SlideTransitionSettings> transitions;
  std::map<size_t, std::vector<SlideObjectAnimation>> animations;
  struct TextStyle {
    CharacterFormat font;
    std::optional<std::string> alignment;
    bool font_in_runs = false;
  };
  struct ChartStyle {
    ChartPresentation display;
    std::vector<ChartLegendText> legend_entries;
    std::map<std::pair<uint32_t, std::optional<size_t>>, ChartSeriesFill> fills;
  };
  // Physical slide indices remain stable until the batch of tab moves is applied.
  std::map<int, std::optional<size_t>> click_destinations;
  std::map<int, TextStyle> text_styles;
  std::map<int, ChartStyle> chart_styles;
  struct NewSlide { size_t section, layout_source; std::string name; };
  std::vector<NewSlide> slides;
  std::vector<SlideChartEdit> charts;
  std::vector<SlideTextBoxEdit> text_boxes;
  struct Connector { size_t section; int from, to; bool arrow; };
  std::vector<Connector> connectors;
  struct Stacking { int shape; size_t after_insertions; std::string direction; };
  std::vector<Stacking> stacking;
  std::map<int, gfx::Point> callout_tips;  // DrawingML adj1 and adj2, relative to the body center.
  std::map<int, std::optional<DrawingShadow>> shadows;
  // Empty source clears the icon. Only built-in assets referenced by an edit carry bytes.
  std::map<int, std::map<size_t, std::string>> category_icons;
  std::map<int, std::string> title_alignments;
  std::map<std::string, std::string> icon_pngs;
  bool empty() const { return transitions.empty() && animations.empty() && click_destinations.empty() && connectors.empty() && stacking.empty() && text_styles.empty() && chart_styles.empty() && title_alignments.empty() && category_icons.empty() && slides.empty() && charts.empty() && text_boxes.empty() && callout_tips.empty() && shadows.empty(); }
};

struct WordStatistics {
  size_t words = 0, characters = 0, with_spaces = 0;
  static std::u16string ParagraphText(const Block& paragraph);
  void AddText(std::u16string_view text);
};

struct DocumentEdits {
  std::optional<uint64_t> previous_word_revision;
  std::optional<WordStatistics> word_statistics;
  bool require_new_destination = false;
  std::optional<std::pair<std::string, gfx::Vector2d>> word_drawing_move;
  SlideObjectEdits slide_objects;
  std::vector<SlideTransformEdit> slide_transform_edits;
  std::optional<std::pair<NoteKey, std::u16string>> note_text;
  std::vector<std::u16string> note_sections;
  static DocumentEdits ReviewRevision(const WordRevisionDecision& decision);
  std::vector<WordRevisionDecision> revision_decisions;
  std::vector<WordTableResize> word_table_resizes;
  struct SlideAction {
    enum class Kind { kHide, kShow, kRename, kMove };
    Kind kind;
    size_t slide;
    size_t destination = 0;
    std::u16string name;
    bool insert_after_previous = false;
  };
  std::optional<SlideAction> slide_action;
  std::optional<std::string> slide_last_view;
  std::optional<std::pair<size_t, bool>> slide_outline_collapse;
  struct SheetAction {
    enum class Kind { kHide, kShow, kColor, kGrid, kView, kCustomView, kRowOutline, kColumnOutline, kRename, kMove };
    Kind kind;
    size_t sheet;
    size_t destination = 0;
    std::optional<uint32_t> color;
    std::u16string name;
  };
  std::vector<WordCommentEdit> added_comments;
  struct SheetNoteEdit {
    std::optional<std::u16string> text;  // Absent to remove the note.
    std::optional<std::u16string> author;  // Present when creating or replacing a note.
  };
  using SheetNoteTexts = std::map<size_t, std::map<CellAddress, SheetNoteEdit>>;
  SheetNoteTexts sheet_note_texts;
  std::map<std::string, WordBookmarkEdit> added_bookmarks;
  std::vector<WordBodyEdit> word_body_edits;
  struct SheetChartEdit : ChartPresentation {
    size_t sheet;
    std::string id;  // Worksheet drawing object ID. Empty for insertion.
    std::optional<std::string> type;
    OfficeChart::Reference source;
    std::optional<int> category_label_rotation;
    std::optional<int> category_label_interval;  // Zero clears an explicit interval.
    std::map<std::string, std::optional<double>> value_axis;  // OOXML field -> value, null restores automatic.
    std::optional<ChartLegendText> legend_text;
    using SeriesFill = ChartSeriesFill;
    std::optional<SeriesFill> series_fill;
    std::map<size_t, std::string> category_icons;
    std::map<std::string, std::string> icon_pngs;
    bool ChangesChartPart() const {
      return source || title || type || legend_position || legend_visible || first_slice_angle || !details.empty() || category_label_rotation ||
             category_label_interval || !value_axis.empty() || series_fill || legend_text || !category_icons.empty();
    }
    std::optional<CellRange> placement;
  };
  std::optional<SheetChartEdit> sheet_chart;
  struct SheetHyperlinkEdit {
    size_t sheet;
    CellAddress cell;
    std::string location, url;
  };
  std::optional<SheetHyperlinkEdit> sheet_hyperlink;
  struct ValidationEdit {
    size_t sheet;
    CellRange range;
    std::vector<std::u16string> choices;
    bool allow_blank;
    std::string type = "list";
    double minimum = 0, maximum = 0;
    bool clear = false;
  };
  struct ConditionalEdit {
    size_t sheet;
    CellRange range;
    std::string type, comparison;
    std::optional<double> value;
    std::optional<uint32_t> fill, color;
  };
  std::optional<ConditionalEdit> conditional_edit;
  std::optional<ValidationEdit> validation_edit;
  struct FreezePanes { size_t sheet; int rows, columns; std::optional<CellAddress> origin; };
  std::optional<FreezePanes> freeze_panes;
  std::optional<SheetAction> sheet_action;
  std::vector<SheetAction> outline_actions;
  using TabAction = std::variant<SheetAction, SlideAction>;
  std::vector<TabAction> tab_actions;
  std::optional<std::pair<size_t, size_t>> move_chapter;
  struct ChartWorkbook {
    std::string part;
    std::shared_ptr<const PackageData> snapshot;
    std::shared_ptr<DocumentEdits> changes;
  };
  std::vector<ChartWorkbook> chart_workbooks;
  std::optional<std::string> review_id;
  std::optional<WordRevision::Kind> review_kind;
  std::optional<bool> accept_cell_merge, accept_section_formatting;
  struct CommentReply { std::string parent_id; std::u16string text; std::u16string author = u"crOffice"; };
  std::optional<CommentReply> comment_reply;
  std::map<std::string, bool> comment_resolutions;
  std::map<std::string, std::u16string> comment_authors;
  std::map<NoteKey, std::u16string> word_note_edits;
  std::map<std::string, WordThreadEdit> comment_edits;
  bool refresh_bound_controls = false;
  bool save_completed_calculation = false;
  bool enable_even_headers = false;
  std::optional<SheetValueFilter> filter;
  struct NewSheetTable {
    size_t sheet;
    CellRange range;
    std::u16string name;
    bool headers;
    std::vector<std::u16string> columns;
  };
  std::optional<NewSheetTable> new_sheet_table;
  struct TableAppearance {
    std::string part;
    std::optional<std::string> name;
    std::map<std::string, bool> flags;
  };
  std::optional<TableAppearance> table_appearance;
  std::optional<std::pair<size_t, CellAddress>> extend_table;
  std::optional<int> append_table_rows;
  bool refresh_pivots = false;
  std::string pivot_part;
  std::set<std::string> opening_pivot_caches;
  std::optional<size_t> pivot_sheet;
  // Session-only grants replayed while serializing pending edits.
  std::map<std::string, std::set<std::u16string>> range_grants;
  using CellKey = std::pair<size_t, CellAddress>;
  // Empty vectors release the cached children of a replaced array formula.
  struct LookupArray {
    int columns = 1;
    std::vector<FormulaResult> values;
    struct Sequence { int rows; double start, step; };
    std::optional<Sequence> sequence;
    CellRange Range(CellAddress origin) const {
      if (sequence) return {origin, {origin.row + sequence->rows - 1, origin.column + columns - 1}};
      return {origin, AddressAt(origin, values.empty() ? 0 : static_cast<int>(values.size() - 1))};
    }
    FormulaResult SequenceValue(CellAddress origin, CellAddress cell) const;
    CellAddress AddressAt(CellAddress origin, int index) const {
      return {origin.row + index / columns, origin.column + index % columns};
    }
  };
  std::map<CellKey, LookupArray> lookup_arrays;
  std::vector<WordChapterCut> chapter_moves;
  std::optional<TocUpdate> toc;
  std::map<size_t, std::string> paragraph_style_edits;
  std::map<std::string, std::map<size_t, std::string>> story_styles;
  using IndexPages = std::pair<std::u16string, std::u16string>;  // First and optional last page label.
  std::optional<std::vector<IndexPages>> index_pages;
  gfx::Range style_selection;
  std::optional<std::pair<size_t, std::string>> paragraph_style;
  std::optional<bool> accept_insertions, accept_deletions, accept_paragraph_formatting;
  std::optional<bool> accept_run_formatting;
  std::optional<bool> forms_protection;
  std::map<size_t, WordCheckboxValue> checkboxes;
  std::vector<std::u16string> added_worksheets;
  struct WorkbookTabs {
    size_t active, first;
    bool operator==(const WorkbookTabs&) const = default;
  };
  std::optional<WorkbookTabs> workbook_tabs;
  struct PaneSelection {
    CellAddress address{1, 0};
    std::vector<CellRange> ranges;
    bool operator==(const PaneSelection&) const = default;
  };
  struct SheetSelection {
    CellAddress address;
    std::string pane;
    std::optional<CellAddress> leading, trailing;
    std::optional<int> zoom;
    bool write_selection = true;
    std::vector<CellRange> ranges;
    std::map<std::string, PaneSelection> panes;
  };
  std::map<size_t, SheetSelection> sheet_selections;
  std::set<SheetTrack> automatic_track_sizes;
  std::map<SheetTrack, double> track_sizes;
  // Preserve the source XF and override only the properties edited by the user.
  std::map<std::pair<size_t, CellAddress>, CellStyleEdit> cell_formats;
  std::map<int, std::string> number_formats;
  std::map<int, gfx::Vector2d> shape_offsets;
  std::map<int, gfx::Size> picture_sizes;
  std::map<int, SlideFillEdit> shape_fills;
  std::map<int, SlideOutlineEdit> shape_outlines;
  std::map<size_t, std::u16string> speaker_note_edits;
  std::map<int, SlideAdjustments> connector_bends;
  std::map<std::string, StorySetup> new_stories;
  ParagraphEdits blocks;
  std::map<std::string, ParagraphEdits> stories;
  // A shared story may require different results in different sections.
  std::map<std::string, std::map<std::pair<size_t, size_t>, std::optional<std::u16string>>> section_page_results;
  std::map<size_t, PageGeometry> pages;
  bool empty() const { return !word_statistics && !word_drawing_move && slide_objects.empty() && slide_transform_edits.empty() && sheet_note_texts.empty() && added_comments.empty() && added_bookmarks.empty() && word_body_edits.empty() && !note_text && word_note_edits.empty() && speaker_note_edits.empty() && revision_decisions.empty() && word_table_resizes.empty() && tab_actions.empty() && section_page_results.empty() && !save_completed_calculation && !refresh_bound_controls && !sheet_chart && !conditional_edit && !sheet_hyperlink && !validation_edit && !freeze_panes && !sheet_action && outline_actions.empty() && !move_chapter && chapter_moves.empty() && !slide_action && !slide_last_view && !slide_outline_collapse && !comment_reply && comment_resolutions.empty() && comment_authors.empty() && comment_edits.empty() && !accept_section_formatting && !accept_cell_merge && lookup_arrays.empty() && chart_workbooks.empty() && !enable_even_headers && !accept_run_formatting && !accept_insertions && !accept_deletions && !accept_paragraph_formatting && !filter && !new_sheet_table && !table_appearance && !extend_table && !refresh_pivots && !toc && paragraph_style_edits.empty() && story_styles.empty() && !index_pages && !paragraph_style && !forms_protection && checkboxes.empty() && added_worksheets.empty() && !workbook_tabs && sheet_selections.empty() && track_sizes.empty() && cell_formats.empty() && shape_offsets.empty() && picture_sizes.empty() && shape_fills.empty() && shape_outlines.empty() && connector_bends.empty() && blocks.empty() && stories.empty() && pages.empty() && new_stories.empty(); }
};

struct Cursor {
  size_t block;
  gfx::Range selection;
};

struct Bookmark {
  size_t block;
  // Index of the first original text run after the bookmark start.
  size_t first_run;
};

struct SaveResult {
  std::string digest;
  bool conflict = false;
  base::Time word_save_time;
  std::optional<uint64_t> word_revision = {};
};

struct WordSection {
  WordGrid grid;
  bool grid_in_tables = false;
  bool top_align_cells_with_floats = false;
  bool protected_for_forms = true;
  bool clip_rows_constrained_by_floating_tables = false;
  bool keep_table_width_beside_frames = false;
  WordGrid GridFor(bool table) const {
    WordGrid result = grid;
    if (table && !grid_in_tables) result.line_pitch = 0;
    return result;
  }
  struct PageBorders {
    CellEdges edges;
    std::array<int, 4> space{};  // DIPs from the reference edge, left/right/top/bottom.
    bool from_page = false;
    bool surround_header = true;
    bool surround_footer = true;
    bool behind_text = false;
    bool first_page = true;
    bool other_pages = true;
  };
  std::optional<PageBorders> page_borders;
  struct LineNumbering {
    enum Restart { kPage, kSection, kContinuous };
    Restart restart = kPage;
    int skip = 0, interval = 1, distance = 8;
  };
  std::optional<LineNumbering> line_numbering;
  std::string vertical_alignment;
  std::string note_restart, note_format;
  bool notes_beneath_text = false;
  int note_start = 1;
  bool setup_editable = false;
  PageGeometry original_geometry;
  PageGeometry geometry;
  void SetGeometry(PageGeometry page);
  struct Column { int width, space; };
  std::vector<Column> columns;
  int equal_columns = 1;
  bool column_separator = false;
  bool rtl_columns = false;
  int column_gap = 48;
  int ColumnCount() const { return columns.empty() ? equal_columns : static_cast<int>(columns.size()); }
  gfx::Rect ColumnBounds(int index) const;
  bool mirror = false;
  bool gutter_top = false;
  bool gutter_right = false;
  int gutter_twips = 0;
  int LeftMargin(int64_t page_number) const {
    return mirror && page_number % 2 == 0 ? margin_right : margin_left;
  }
  int RightMargin(int64_t page_number) const {
    return mirror && page_number % 2 == 0 ? margin_left : margin_right;
  }
  int paper_width = 816;
  int paper_height = 1056;
  bool title_page = false;
  std::set<std::pair<bool, std::string>> direct_story_refs;
  int header_distance = 48;
  int footer_distance = 48;
  int margin_left = 96;
  int margin_right = 96;
  int margin_top = 96;
  int margin_bottom = 96;
  int start = -1;
  std::string numbering = "decimal";
  int chapter_level = 0;
  char16_t chapter_separator = u'-';
  std::string type;
  std::map<std::string, std::string> headers;
  std::map<std::string, std::string> footers;
  bool vertical_text = false, rotated_east_asian = false;
};

std::u16string WordNumber(int64_t number, std::string_view format, const std::string& language = {});

struct CellDataBar {
  uint32_t color;
  double fraction;
  bool show_value;
  bool rtl;
  double axis = 0;
  bool gradient = true;
  std::optional<uint32_t> axis_color, border;
};

struct CellIcon {
  enum Family { kArrows, kQuarters, kSymbols, kLights, kFourArrows, kFiveArrows, kFourLights,
                kGrayArrows, kFourGrayArrows, kFiveGrayArrows, kFlags, kFramedLights, kSigns,
                kCircledSymbols, kRedToBlack, kFourRating, kFiveRating, kStars, kTriangles, kBoxes, kNoIcons };
  Family family;
  int level;
  bool show_value, rtl;
};

struct CellBrush {
  std::optional<WordShading> pattern;
  SlideGradient gradient;
};

struct SheetDiagonal {
  CellBorder line;
  bool up = false, down = false;
};

struct DifferentialStyle {
  std::optional<SheetDiagonal> diagonal;
  std::optional<CellDataBar> bar;
  struct NumberFormat { int id; std::string code; };
  std::optional<NumberFormat> number_format;
  std::optional<uint32_t> fill, foreground;
  std::optional<bool> bold, italic;
  std::string horizontal, vertical;
  std::optional<bool> wrap, strike, justify_last_line;
  std::optional<SheetUnderline> underline;
  std::string font_family;
  int font_size = 0;
  std::optional<CellIcon> icon;
  std::shared_ptr<const CellBrush> brush;
  CellEdges edges{};
};

struct CellStyle {
  std::optional<SheetThemeColor> font_theme, fill_theme;
  bool has_fill = false;
  DifferentialStyle appearance;
  bool explicit_font_color = false, explicit_family = false, explicit_size = false, explicit_underline = false, explicit_strike = false;
  bool quote_prefix = false;
  bool explicit_number_format = false, explicit_wrap = false;
  std::optional<bool> justify_last_line;
  bool shrink_to_fit = false;
  double StackedHeight(std::u16string_view text, double default_points, double row_minimum) const;
  bool stacked_text = false;
  int reading_order = 0;
  int indent = 0;
  int text_angle = 0;  // Counterclockwise degrees from horizontal.
  CellEdges edges;
  std::string font_name;
  double font_points = 0;
  int font_size = 0;
  SheetUnderline underline = SheetUnderline::kNone;
  bool strike = false;
  std::string horizontal, vertical;
  bool wrap_text = false;
  int number_format = 0;
  bool locked = true;
  bool hidden = false;
};

struct CellValidation {
  enum class Alert { kStop, kWarning, kInformation };
  Alert alert = Alert::kStop;
  bool show_error = false;
  bool show_list = false;
  bool broken_list_source = false;
  std::string type_name;  // Source rule type, even if its formula cannot be evaluated.
  std::string list_formula;
  std::optional<size_t> list_formula_sheet;  // Evaluate a reference relative to the validation target.
  std::u16string prompt;
  enum class Type { kAny, kList, kWhole, kDecimal, kTextLength, kDate, kTime, kCustom };
  Type type = Type::kList;
  std::string custom_expression, lower_expression, upper_expression;
  struct ListSource {
    size_t sheet;
    CellBoundReference first, last;
    std::optional<CellRange> Resolve(CellAddress origin, CellAddress target) const;
  };
  std::optional<ListSource> list_source;
  std::vector<CellRange> ranges;
  std::vector<std::u16string> choices;
  std::string comparison;
  std::optional<CellBoundReference> first_ref, second_ref;
  double first = 0;
  double second = 0;
  bool allow_blank = false;
  std::u16string title;
  std::u16string message;
  std::optional<double> TemporalValue(std::string_view text, bool date1904) const;
  bool HasValidationUI() const { return show_error || show_list || !prompt.empty() || broken_list_source; }
  bool VisitChoices(const OfficeDocument& document, CellAddress target, base::FunctionRef<bool(const std::u16string&)> visit,
                    bool* resolved = nullptr) const;
  bool Accepts(std::u16string_view text, const OfficeDocument& document, CellAddress target, std::optional<double> date, double lower, double upper) const;
};

struct ConditionalCellRule {
  std::string expression;
  std::string time_period;
  int priority;
  bool stop;
  std::optional<size_t> style;
  std::shared_ptr<const DifferentialStyle> inline_style;
  size_t range_group;
  std::string comparison;
  std::string first, second;
  std::array<Calculation, 2> literal_thresholds;
  void SetMatchText(std::u16string text);
  std::optional<std::u16string> match_text;
  std::shared_ptr<const re2::RE2> search_pattern;
  std::optional<bool> contains_errors, contains_blanks;
  enum class Statistic { kNone, kTop, kBottom, kAbove, kBelow };
  Statistic statistic = Statistic::kNone;
  int rank = 0, deviations = 0;
  bool percent = false, include_equal = false;
  struct ColorStop {
    enum Type { kMin, kMax, kAutoMin, kAutoMax, kNumber, kPercent, kPercentile, kFormula };
    Type type;
    double value;
    uint32_t rgb;
    std::optional<SheetCommand> formula;
    bool inclusive = true;
  };
  std::optional<CellIcon::Family> icons;
  std::vector<std::pair<CellIcon::Family, int>> custom_icons;
  bool reverse_icons = false;
  std::vector<ColorStop> scale;
  bool data_bar = false, show_value = true;
  int min_length = 10, max_length = 90;
  struct DataBarOptions {
    enum Axis { kAutomatic, kMiddle, kNone } axis = kAutomatic;
    std::optional<bool> rtl;
    bool gradient = true;
    std::optional<uint32_t> negative, axis_color, border, negative_border;
  };
  std::optional<DataBarOptions> extended_bar;
  enum class Frequency { kNone, kDuplicate, kUnique };
  Frequency frequency = Frequency::kNone;
  struct Frequencies {
    uint64_t revision, generation;
    bool fold_width = false;
    std::map<decltype(FormulaResult::value), size_t> counts;
    std::map<std::u16string, size_t> wildcard_counts;
  };
  mutable std::optional<Frequencies> frequencies;
  struct ScaleLimits {
    uint64_t revision, generation;
    std::vector<double> values;
  };
  mutable std::optional<ScaleLimits> limits;
};

struct SheetTable {
  size_t sheet;
  CellRange range;
  int headers, totals;
  std::map<std::u16string, int> columns;
  std::string part;
  struct QueryField { unsigned id, table_column; bool bound, fill_formulas; };
  std::map<int, QueryField> query_fields;
  int unbound_left = 0, unbound_right = 0;
  bool IsBoundQueryColumn(int column) const {
    auto field = query_fields.find(column);
    return field != query_fields.end() && field->second.bound &&
           column >= range.first.column + unbound_left && column <= range.last.column - unbound_right;
  }
  std::u16string connection_name;
  unsigned connection_id = 0;
  struct Formula { std::string expression; bool array; };
  std::map<int, Formula> calculated_columns;
  struct Total { std::string label; std::optional<Formula> formula; };
  std::map<int, Total> total_columns;
  std::u16string display_name;
  std::string style_name;
  bool striped_rows = false, striped_columns = false, first_column = false, last_column = false;
  std::vector<std::u16string> column_names;
};

// Criteria saved with a worksheet or table AutoFilter.
struct AutoFilterColumn {
  int column;
  enum Kind { kValues, kCustom, kCalendarMonths, kDynamicInterval, kAboveAverage, kBelowAverage, kColor, kIcon, kRank, kUnknown } kind = kUnknown;
  std::set<std::u16string> values;
  std::optional<CellIcon::Family> icon_family;
  int icon_id = -1;
  double rank = 0;
  bool top = true, percent = false;
  std::optional<double> rank_cutoff;
  bool fill_color = true;
  std::optional<uint32_t> color;
  std::string dynamic_type;
  bool has_bounds = false;
  unsigned calendar_months = 0;  // Bit zero is January.
  double threshold = 0, upper_bound = 0;
  std::set<std::array<int, 6>> dates;  // Unspecified components are -1, including time at midnight.
  bool blanks = false;
  bool match_all = false;
  std::vector<std::u16string> comparisons;
};

// Row numbers are one-based. Offsets are unscaled DIPs from the top of row 1.
class SheetRowGeometry {
 public:
  static constexpr int kLastRow = 1048576;
  SheetRowGeometry();
  SheetRowGeometry(const SheetRowGeometry&);
  SheetRowGeometry& operator=(const SheetRowGeometry&);
  SheetRowGeometry(SheetRowGeometry&&) noexcept;
  SheetRowGeometry& operator=(SheetRowGeometry&&) noexcept;
  ~SheetRowGeometry();
  // The importer supplies boundaries in increasing order, including default
  // spans for omitted rows. Each span extends up to the next boundary.
  void AppendSpan(int first, double points, bool hidden);
  int Offset(int row) const;
  int RowAtOffset(int y) const;
  void VisitVisibleRows(int top, int bottom, base::FunctionRef<void(int, int, int)> visit) const;
  bool Hidden(int row) const;
  double Height(int row) const { return spans_[SpanAt(row)].points; }
  double SetHeight(int row, double points);

 private:
  struct Span {
    int first, top, pixels;
    double points;
    bool hidden;
    int Offset(int row) const { return top + (row - first) * pixels; }
    bool Matches(double height, bool hide) const { return points == height && hidden == hide; }
  };
  size_t SpanAt(int row) const;
  size_t SplitAt(int row);
  std::vector<Span> spans_;
};

struct SheetTableStyle {
  enum Area { kWhole, kColumn1, kColumn2, kRow1, kRow2, kLastColumn, kFirstColumn,
              kHeader, kTotal, kFirstHeader, kLastHeader, kFirstTotal, kLastTotal, kPageLabel, kPageValue, kAreaCount };
  struct Element {
    DifferentialStyle style;
    std::array<CellBorder, 6> edges;  // Outer sides, then internal horizontal and vertical edges.
    int size = 1;
  };
  CellRange range;
  bool header, total, rows, columns, first, last;
  struct PivotLayout { int header_rows, label_columns, total_rows, total_columns; };
  std::optional<PivotLayout> pivot;
  std::array<Element, kAreaCount> elements;
  std::optional<std::array<CellBorder, 6>> table_border;
  std::map<int, Element> data_styles;
  // -1 designates a table-wide override, other keys are worksheet columns.
  enum Region { kDataRegion, kHeaderRegion, kTotalRegion };
  std::map<std::pair<int, Region>, Element> overrides;
};

struct SheetDrawing {
  enum class ChartType { kOther, kClusteredColumn, kStackedColumn, kPie };
  ChartType chart_type = ChartType::kOther;
  std::string chart_id;
  struct Marker { CellAddress cell; gfx::Vector2d offset; };
  Marker from, to;
  // Maps a grouped child's local pixels to fractions of the sheet anchor.
  struct GroupMember { gfx::Transform transform; gfx::Size size; };
  std::optional<GroupMember> group_member;
  gfx::Point absolute;
  gfx::Size extent;
  bool in_cell = false;
  bool two_cell = false, fixed_origin = false, fixed_size = false;
  std::shared_ptr<const SlideGeometry> geometry;
  float soft_edge = 0, rotation = 0;
  bool flip_x = false, flip_y = false;
  struct PictureShadow {
    DrawingShadow effect;
    float scale_x, scale_y, anchor_x, anchor_y;
  };
  std::optional<PictureShadow> picture_shadow;
  int original_top = 0, original_bottom = 0;
  bool wrap_text = true;
  TextOverflow text_overflow = TextOverflow::kOverflow;
  InlinePicture picture;
  std::vector<Run> runs;
  gfx::Insets insets;
  struct Paragraph { size_t first_run, end_run; std::string alignment; };
  std::vector<Paragraph> paragraphs;
  std::string vertical, external;
  std::optional<std::pair<size_t, CellAddress>> destination;
  std::optional<uint32_t> fill, stroke;
  float stroke_width = 1;
  gfx::Size bevel;
  gfx::Vector2dF light_direction{0, -1};
  std::optional<std::pair<size_t, CellAddress>> text_link;
};

struct WorksheetStyles {
  std::string worksheet_part;  // Stable across worksheet rename and reorder.
  bool chart_sheet = false;
  std::vector<SheetDrawing> drawings;
  struct SparklineGroup {
    enum Type { kLine, kColumn, kWinLoss } type = kLine;
    struct Member { size_t sheet; CellRange range; };
    std::vector<Member> members;
    std::optional<Member> dates;
    std::optional<uint32_t> first_color, last_color, high_color, low_color;
    std::optional<double> minimum, maximum;
    bool group_min = false, group_max = false, hidden = false, rtl = false, axis = false;
    bool negative = false, markers = false;
    std::string blanks;
    uint32_t series_color = 0x376092, negative_color = 0xc0504d, marker_color = 0x376092, axis_color = 0;
  };
  std::vector<SparklineGroup> sparkline_groups;
  std::map<CellAddress, std::pair<size_t, size_t>> sparklines;
  struct Hyperlink {
    CellRange range;
    std::optional<std::pair<size_t, CellAddress>> destination;
    std::string external;
    std::u16string tooltip;
  };
  std::map<CellAddress, Hyperlink> cell_links;
  std::vector<Hyperlink> range_links;
  const Hyperlink* HyperlinkAt(CellAddress address) const {
    if (auto entry = cell_links.find(address); entry != cell_links.end()) return &entry->second;
    auto it = std::ranges::find_if(range_links, [&](const auto& link) { return link.range.Contains(address); });
    return it == range_links.end() ? nullptr : &*it;
  }
  struct Note {
    WordComment comment;
    std::shared_ptr<const WordCommentThread> thread;
    std::string horizontal_alignment, vertical_alignment;
    bool visible = false;
    std::optional<std::array<int, 8>> anchor;
    std::vector<Run> runs;
  };
  struct SortKey {
    int index, priority;
    bool descending;
    std::string by, icon_set;
    std::u16string custom_list;
    int format = -1, icon = -1;
  };
  struct Filter {
    CellRange range;
    std::string part;
    std::set<int> hidden_buttons;
    std::map<int, AutoFilterColumn> criteria;
    std::vector<SortKey> sort_keys;
    std::optional<CellRange> sort_range;
    std::string sort_method;
    bool case_sensitive = false, sort_columns = false, worksheet_filter = false;
  };
  std::vector<Filter> filters;
  std::vector<SortKey> sorted_columns, sorted_rows;
  std::optional<CellRange> sheet_sort_range;
  bool sort_case_sensitive = false, sort_left_to_right = false;
  bool HasFilterButton(CellAddress cell) const {
    for (const auto& table : pivots) for (const auto& page : table.page_fields)
      if (page.button.range.first == cell) return true;
    return std::ranges::any_of(filters, [&](const Filter& filter) {
      return filter.range.first.row == cell.row && filter.range.Contains(cell) && !filter.hidden_buttons.contains(cell.column);
    });
  }
  bool allow_filters = true;
  std::set<int> manual_filter_rows;
  std::vector<SheetTableStyle> tables;
  DifferentialStyle TableStyleAt(CellAddress cell, CellEdges* edges = nullptr) const;
  std::map<CellAddress, Note> notes;
  std::optional<uint32_t> tab_color;
  struct PivotTable {
    std::string part;
    CellRange result;
    std::optional<size_t> style;
    // Each field stores the worksheet cells that introduce its row items.
    struct LabelField { int column; std::vector<std::pair<int, int>> spans; };
    std::vector<LabelField> printed_labels;
    int title_rows = 0, title_columns = 0;
    bool hide_values_row = false;
    struct PageField {
      int field;
      Filter button;
      struct Item { int index; std::u16string label; bool selected; };
      std::vector<Item> items;
    };
    std::vector<PageField> page_fields;
    // Some reports declare filters without laying out worksheet filter buttons.
    std::map<int, std::vector<std::u16string>> unplaced_filter_selections;
    struct Field {
      int index;
      std::string role, aggregation;
      std::u16string name, source_name;
    };
    std::vector<Field> fields;
    std::u16string name;
    struct ResultAxis {
      struct Line {
        std::map<int, int> members;
        int measure = -1;
        bool visible = true;
      };
      std::set<int> fields;
      std::vector<Line> lines;
    };
    bool show_data_tips = true;
    std::map<std::pair<int, int>, std::u16string> member_captions;
    std::optional<std::u16string> missing_caption, error_caption;
    CellAddress data_origin{0, 0};
    bool IsValuePosition(CellAddress cell) const {
      if (!data_origin.row || !result.Contains(cell) || cell.row < data_origin.row || cell.column < data_origin.column) return false;
      const auto visible = [](const ResultAxis& axis, size_t i) {
        return i < axis.lines.size() ? axis.lines[i].visible : axis.fields.empty();
      };
      return visible(row_axis, cell.row - data_origin.row) && visible(column_axis, cell.column - data_origin.column);
    }
    ResultAxis row_axis, column_axis;
    bool ReferencedBy(const CellRange& area) const;
    std::map<std::u16string, int> measures, field_names;
    std::map<int, std::map<std::u16string, int>> member_names;
  };
  std::vector<PivotTable> pivots;
  bool InPivot(CellAddress address) const;
  struct Scalar {
    size_t style;
    SheetValue type;
    gfx::Range text;
    bool has_value;
  };
  // Original scalar cells of large sheets. Edited cells in blocks take precedence.
  using ScalarMap = base::flat_map<CellAddress, Scalar>;
  std::shared_ptr<const std::u16string> scalar_text;
  std::u16string_view ScalarText(const Scalar& value) const {
    return std::u16string_view(*scalar_text).substr(value.text.start(), value.text.length());
  }
  std::shared_ptr<const ScalarMap> scalars = std::make_shared<const ScalarMap>();
  std::vector<ConditionalCellRule> conditions;
  struct ConditionalFormatInfo {
    size_t range_group;
    int priority;
    bool stop, supported;
    std::string type, comparison;
    std::vector<std::string> formulas;
    std::optional<uint32_t> fill, color;
  };
  std::vector<ConditionalFormatInfo> conditional_formats;
  struct ConditionalRanges {
    std::vector<CellRange> areas;
    // A row segment maps to disjoint, sorted inclusive column intervals.
    std::map<int, std::vector<std::pair<int, int>>> bands;
    explicit ConditionalRanges(std::vector<CellRange> ranges);
    ConditionalRanges(const ConditionalRanges&);
    ConditionalRanges& operator=(const ConditionalRanges&);
    ConditionalRanges(ConditionalRanges&&) noexcept;
    ConditionalRanges& operator=(ConditionalRanges&&) noexcept;
    ~ConditionalRanges();
    bool Contains(CellAddress cell) const;
  };
  std::vector<ConditionalRanges> conditional_ranges;
  std::optional<double> default_column_width;
  int base_column_width = 8;
  std::map<int, int> best_fit_ranges;
  std::map<int, double> auto_widths;
  bool IsBestFit(int column) const {
    auto it = best_fit_ranges.lower_bound(column);
    return it != best_fit_ranges.end() && it->second <= column && !resized_columns.contains(column);
  }
  std::map<int, std::pair<int, double>> column_widths;
  struct StackedRow {
    double minimum, original = 0;
  };
  std::map<int, StackedRow> stacked_rows;
  SheetRowGeometry row_geometry;
  std::optional<double> default_descent;
  std::map<int, double> row_descents;
  std::optional<double> RowDescent(int row) const {
    auto it = row_descents.find(row);
    return it == row_descents.end() ? default_descent : std::optional(it->second);
  }
  std::map<int, double> resized_rows, resized_columns;
  bool format_cells_allowed = true;
  bool format_rows_allowed = true, format_columns_allowed = true;
  CellAddress last_cell;
  struct SharedFormula { CellAddress master; CellRange range; std::string expression; };
  std::map<unsigned, SharedFormula> shared_formulas;
  CellAddress active_cell{1, 0};
  std::vector<CellRange> selected_ranges;
  std::string selected_chart_id;  // Transient worksheet drawing selection.
  bool selection_changed = false, zoom_edited = false;
  int zoom_percent = 100, saved_zoom_percent = 100;
  CellAddress saved_active_cell{1, 0};
  std::vector<CellRange> saved_ranges;
  int frozen_columns = 0, frozen_rows = 0;
  int split_x = 0, split_y = 0;  // Ordinary split positions in device-independent pixels.
  std::optional<CellAddress> leading_origin;
  std::string split_pane, saved_split_pane;
  std::map<std::string, DocumentEdits::PaneSelection> panes, saved_panes;
  std::optional<CellAddress> pane_origin;
  std::vector<CellValidation> validations;
  const CellValidation* Validation(CellAddress cell, bool include_inactive = false) const;
  bool right_to_left = false;
  struct PrintPage {
    std::vector<CellRange> areas;
    gfx::Size paper{816, 1056};
    gfx::Size dpi{96, 96};
    gfx::Insets margins = gfx::Insets::VH(72, 67);
    int scale = 100, fit_width = 1, fit_height = 1;
    enum class Comments { kNone, kAsDisplayed, kAtEnd } comments = Comments::kNone;
    enum class Errors { kDisplayed, kBlank, kDash, kNA } errors = Errors::kDisplayed;
    bool fit = false, black_and_white = false, draft = false;
    struct Titles { std::pair<int, int> rows{}, columns{}; } titles;
    std::map<std::string, InlinePicture> header_pictures;
    struct HeadFoot { std::optional<std::u16string> header, footer; };
    std::array<HeadFoot, 3> head_foot;  // odd/default, even, first
    int header_margin = 29, footer_margin = 29, first_number = 1;
    bool different_first = false, different_even = false, over_then_down = false;
    bool align_margins = true, scale_header = true, gridlines = false, headings = false;
    bool center_horizontal = false, center_vertical = false;
    std::set<int> row_breaks, column_breaks;
  };
  PrintPage print_page;
  enum class View { kNormal, kPageLayout, kPageBreakPreview } view = View::kNormal;
  static constexpr std::array<const char*, 3> zoom_attributes{
      "zoomScaleNormal", "zoomScalePageLayoutView", "zoomScaleSheetLayoutView"};
  std::array<int, 3> view_zoom{100, 100, 60};
  bool show_gridlines = true;
  struct OutlineGroup { int first, last; bool collapsed; };
  // The summary and detail indices use the one-based coordinates in the file.
  using Outline = std::map<int, OutlineGroup>;
  Outline row_outline, column_outline;
  bool show_outline = true;
  bool DrawGridlines(bool printing = false) const { return (printing || view == View::kPageLayout) ? print_page.gridlines && !print_page.draft : show_gridlines; }
  bool MonochromePage(bool printing = false) const { return (printing || view == View::kPageLayout) && print_page.black_and_white; }
  bool OmitCellShading(bool printing = false) const { return (printing || view == View::kPageLayout) && (print_page.black_and_white || print_page.draft); }
  bool show_headings = true;
  bool show_formulas = false;
  bool show_zeros = true;
  bool recalc_on_load = false;
  bool protected_contents = false;
  struct RangePassword {
    std::string algorithm, digest, salt;
    unsigned spins = 0;
    std::optional<uint16_t> legacy;
    bool Matches(std::u16string_view password) const;
  };
  struct PasswordRange {
    ConditionalRanges cells;
    RangePassword verifier;
    bool unlocked = false;
  };
  std::string protected_part;
  std::map<std::u16string, PasswordRange> password_ranges;
  bool HasRangePassword(CellAddress address) const {
    return std::ranges::any_of(password_ranges, [&](const auto& entry) { return entry.second.cells.Contains(address); });
  }
  std::optional<ConditionalRanges> editable_ranges;
  bool select_locked = true, select_unlocked = true;
  std::map<int, size_t> rows;
  // Nonoverlapping column ranges keyed by their last column (zero based).
  std::map<int, std::pair<int, size_t>> columns;
  std::set<int> filtered_rows, uncertain_filter_rows;
  // Rows excluded by just one filter can be offered again in that column's menu.
  std::map<int, std::pair<size_t, int>> sole_filter;
  bool RowHidden(int row) const { return row_geometry.Hidden(row); }
  std::map<int, int> hidden_columns;  // Last column to first column, zero based.
  struct DataTable {
    CellRange results;
    CellAddress input;
    bool row_oriented;
    std::optional<CellAddress> second_input;
  };
  std::map<CellAddress, DataTable> data_tables;
  std::vector<CellRange> array_results;
  std::map<CellAddress, CellRange> lookup_arrays, cached_dynamic_ranges;
  // Legacy array formulas retain their declared footprint and original metadata.
  std::set<CellAddress> fixed_formula_arrays;
  std::map<std::pair<int, int>, CellRange> vertical_lookup_ranges;
  std::vector<CellRange> merges;
  // Each row interval is stored in disjoint nodes of a binary row tree.
  std::map<int, std::vector<size_t>> merge_columns;
  void IndexMerges();
  const CellRange* MergeAt(CellAddress address) const;
  CellAddress Anchor(CellAddress address) const;
  CellAddress SelectionAnchor(CellAddress address) const;
  bool Hidden(CellAddress address) const;
  size_t At(CellAddress address) const;
};

// A read-only projection used until the complete editable document is ready.
// A missing section or row requests the position recorded in the file.
struct OpeningViewport {
  std::optional<size_t> section;
  int row = 0;
  int height = 0;
  int first_row = 0;
  int last_row = 0;
};

class OfficeDocument {
 public:
  OfficeDocument();
  ~OfficeDocument();
  OfficeDocument(const OfficeDocument&) = delete;
  OfficeDocument& operator=(const OfficeDocument&) = delete;

  // Open and Write run on the blocking sequence. Editing runs on the UI thread.
  using PreviewCallback = base::OnceCallback<void(std::unique_ptr<OfficeDocument>)>;
  static std::unique_ptr<OfficeDocument> Open(const base::FilePath& source, int viewport_height = 0,
                                              PreviewCallback preview = {}, bool* depth_exceeded = nullptr, std::string* unsupported_part = nullptr);
  static std::unique_ptr<OfficeDocument> Preview(std::shared_ptr<const PackageData> snapshot,
                                                 OpeningViewport viewport);
  std::optional<OpeningViewport> opening_viewport;
  static SaveResult Write(std::shared_ptr<const PackageData> snapshot, base::FilePath source,
                          base::FilePath destination,
                          std::string expected_digest, DocumentEdits changes, WordFieldValues fields, bool refresh_file_name = false);
  void Edit(Cursor before, gfx::Range after, std::u16string_view text, const CharacterFormat* typing = nullptr);
  Cursor Split(Cursor cursor, std::u16string_view pasted = {}, const CharacterFormat* typing = nullptr,
               base::span<const DraftRole> roles = {});
  std::optional<size_t> TitleParagraph(Cursor cursor) const;
  Cursor InsertDraft(Cursor cursor, const WordDraft& draft, const CharacterFormat* typing);
  bool CanInsertTable(size_t block, int rows, int columns) const;
  std::vector<Block> TableCells(const Block& anchor, size_t block_count, int rows, int columns, uint64_t id) const;
  Cursor InsertTable(Cursor cursor, int rows, int columns);
  Cursor Join(Cursor cursor, size_t right);
  bool StructuralHistory(bool redo) const;
  gfx::Range ReplaceText(Cursor cursor, base::span<const gfx::Range> matches,
                         std::u16string_view replacement, const CharacterFormat* typing);
  // Ranges refer to the source paragraph, in UTF-16 units. Apply from one
  // snapshot so replacement text is never matched again in the same edit.
  static bool RewriteRanges(Block& block, base::span<const gfx::Range> matches,
                            std::u16string_view replacement, const CharacterFormat* format);
  Block EmptyStoryParagraph() const;
  void CommitStory(const std::string& part, const std::optional<StorySetup>& setup,
                   std::vector<Block> changed);
  std::string StoryHistory(bool redo) const;
  size_t BookmarkBlock(const Bookmark& bookmark) const;
  void NumberParagraphs();
  void RefreshCaptionFields();
  static WordFieldValues SavedPropertyValues(const std::vector<Block>& story, base::Time instant, const base::FilePath& path, std::optional<uint64_t> revision);
  bool AcceptWordSaveTime(base::Time instant, std::optional<uint64_t> revision);
  base::Time last_word_save;
  std::optional<uint64_t> word_revision;
  bool has_file_name_field = false, can_edit_word_charts = false;
  bool update_fields_on_open = false, has_table_formulas = false, has_calculated_forms = false, has_property_fields = false, word_fields_updated = false;
  WordStatistics CountWordStatistics(bool include_notes = false) const;
  void UpdateWordFields(bool layout_results_changed, bool clocks_only = false, bool calculated_forms_only = false);
  std::optional<std::u16string> StyleReference(const Run& run, size_t first, size_t end,
                                               size_t first_offset = 0, size_t last_offset = SIZE_MAX,
                                               bool header = false, const WordListNumber* source = nullptr) const;
  struct StyleSpan { size_t block, begin, end; };
  std::map<std::string, std::vector<StyleSpan>> referenced_paragraphs;
  static void NumberSlideParagraphs(base::span<Block> paragraphs);
  void ApplyFormat(Cursor cursor, const CharacterFormat& format);
  // Ranges are sorted, non-overlapping UTF-16 offsets in the same block.
  void ApplyFormat(Cursor cursor, const CharacterFormat& format, base::span<const gfx::Range> ranges);
  static void ApplyParagraphPatch(Block& updated, const ParagraphPatch& patch);
  void FormatParagraph(Cursor cursor, const ParagraphPatch& patch);
  bool CanSetPage(size_t section, const PageSetup& setup) const;
  void SetPage(size_t section, const PageSetup& setup);
  bool PageHistory(bool redo) const;
  bool CommitSlideText(const std::map<size_t, Block>& paragraphs);
  std::optional<DocumentEdits> WordScriptChanges(Cursor cursor, std::map<size_t, Block> paragraphs,
                                               ScriptWordEdits edits) const;
  bool CommitScriptEdits(Cursor before, Cursor after, std::map<size_t, Block> paragraphs, ScriptWordEdits edits,
                         std::map<size_t, std::vector<gfx::Range>>* feedback_ranges = nullptr);
  std::unique_ptr<OfficeDocument> SheetScriptSnapshot() const;
  bool SetScriptCell(size_t sheet, CellAddress address, std::u16string text, CellInputType type, bool& changed);
  bool SetScriptCellFormat(size_t sheet, CellAddress address, const CharacterFormat& font,
                           std::optional<uint32_t> fill, bool& changed, const CellStyleEdit& layout = {});
  bool CopyScriptCellStyle(size_t sheet, CellAddress at, size_t style, size_t base_style, bool& changed);
  bool CommitScriptCells(ScriptCells cells, const std::map<size_t, CellStyle>& script_styles = {},
                         const std::map<int, std::string>& formats = {},
                         std::vector<std::u16string> added_sheets = {},
                         const std::map<SheetTrack, double>& sizes = {});
  bool ScriptHistory(bool redo) const;
  void SetAlignment(Cursor cursor, std::string alignment);
  std::optional<Cursor> Undo();
  std::optional<Cursor> Redo();
  uint64_t last_edit() const { return next_revision_; }
  bool can_undo() const { return position_ > 0; }
  bool can_redo() const { return position_ < history_.size(); }
  uint64_t revision() const {
    return script_revision_.value_or(position_ ? history_[position_ - 1].revision : 0);
  }
  size_t sheet_cell_generation() const { return next_cell_id_; }
  uint64_t calculation_generation() const { return calculation_generation_; }
  bool dirty() const { return saved_revision_ != revision() || saved_calculation_generation_ != calculation_generation_; }
  bool HasUnsavedSheetSelection() const;
  void MarkSaved(base::FilePath destination, std::string digest, uint64_t revision, uint64_t generation);
  DocumentEdits Changes(const std::map<size_t, Block>* slide_text = nullptr) const;
  std::optional<double> Summarize(size_t section, const SheetCommand& command) const;
  bool CanWriteFormula(size_t section, const SheetCommand& command) const;
  std::optional<size_t> WriteFormula(size_t section, const SheetCommand& command);
  bool HasQuotePrefix(const Block& cell) const;
  std::u16string CellEntryText(const Block& cell) const;
  std::u16string PivotTooltip(size_t sheet, CellAddress address) const;
  const WorksheetStyles::Hyperlink* CellHyperlink(size_t sheet, CellAddress address) const;
  std::u16string FormulaTooltip(const Block& cell) const;
  std::u16string CellDisplay(const Block& cell, std::optional<uint32_t>* color = nullptr,
                             const Calculation& calculated = {}, const DifferentialStyle* conditional = nullptr) const;
  bool AcceptsCellInput(const CellValidation& rule, const Block& cell, std::u16string_view text,
                        std::optional<CellInputType> type = {}) const;
  bool MayEnterPercentage(size_t style) const;
  std::optional<double> EnteredPercentage(const Block& cell, std::u16string_view input) const;
  std::optional<double> ParseCellNumber(size_t style, std::string_view input) const;
  std::optional<double> CellNumber(const Block& cell) const;
  bool BooleanCellInput(const Block& cell, std::u16string_view text) const;
  bool NumericCellInput(const Block& cell, const Run& first_run) const;
  size_t CellPosition(size_t sheet, CellAddress address) const;
  std::optional<CellRange> SuggestAggregateRange(size_t sheet, CellAddress target) const;
  Block ExpandScalar(size_t sheet, CellAddress address, const WorksheetStyles::Scalar& scalar) const;
  std::u16string FilterValue(const Block& cell) const;
  std::optional<uint32_t> FilterColor(size_t sheet, CellAddress address, const Block* cell,
                                      const DifferentialStyle& conditional, bool fill) const;
  bool UpdateFilterBounds(size_t sheet, CellRange range, AutoFilterColumn& filter) const;
  void ClassifyFilterRows(size_t sheet, CellRange range, base::span<const int> hidden_rows,
                          const AutoFilterColumn& filter, std::optional<size_t> filter_index = {}, bool reapply = false);
  bool VisitStoredSheetCells(size_t sheet, CellRange range, base::FunctionRef<bool(const Block&)> visit,
                            size_t* formula_visits = nullptr) const;
  bool VisitSheetCells(size_t sheet, CellRange range, base::FunctionRef<bool(const Block&)> visit,
                       size_t* formula_visits = nullptr) const;
  std::optional<size_t> OpenBlankCell(size_t sheet, CellAddress address, bool for_selection = false);
  bool CanSelectCell(size_t sheet, CellAddress address) const;
  bool CanSelectRange(size_t sheet, const CellRange& range) const;
  std::optional<CellAddress> NextProtectedCell(size_t sheet, CellAddress from, bool horizontal, bool backwards) const;
  std::map<std::string, std::set<std::u16string>> range_grants;
  bool CanEditSheetNote(size_t sheet, CellAddress address) const;
  bool CanEditCell(size_t sheet, CellAddress address, size_t style) const;
  bool CanAddWorksheet() const { return format == "xlsx" && !opening_viewport && !workbook_structure_locked; }
  static bool ValidWorksheetName(std::u16string_view name);
  bool CanAddNamedWorksheet(const std::u16string& name) const;
  bool AddWorksheet(std::u16string name);
  bool AddWorksheet();
  bool WorksheetHistory(bool redo) const;
  bool workbook_structure_locked = false;
  std::set<std::u16string> other_tab_names;
  std::map<std::u16string, size_t> workbook_tab_numbers;
  std::vector<size_t> section_tab_numbers;
  bool CanResizeTrack(SheetTrack track) const;
  int SheetDigitWidth() const;
  gfx::FontList SheetCellFont(size_t style) const;
  static double ColumnWidthForText(std::u16string_view text, const gfx::FontList& font, int digit);
  bool AutoFitRows(size_t sheet, CellRange range, double maximum,
                   base::FunctionRef<std::u16string(const Block&)> display,
                   std::map<SheetTrack, double>& sizes) const;
  bool AutoFitColumns(size_t sheet, CellRange range, double maximum,
                      base::FunctionRef<std::u16string(const Block&)> display, std::map<SheetTrack, double>& sizes) const;
  bool ResizeTrack(SheetTrack track, double size);
  enum class DrawingDisplay { kAll, kPlaceholders, kNone };
  DrawingDisplay drawing_display = DrawingDisplay::kAll;
  bool date1904 = false, unicode_length = false, r1c1_headings = false;
  bool CurrentFormulaCache(const Block& cell) const;
  std::optional<SheetCommand> EnteredFormula(const Block& cell) const;
  bool calculation_complete = true;
  bool full_calculation_on_load = false;
  bool force_full_calculation = false;
  bool WorkbookRequestsCalculation() const {
    return !calculation_complete || full_calculation_on_load || force_full_calculation;
  }
  bool full_precision = true;
  double DisplayPrecision(size_t style, double value) const;
  bool manual_calculation = false, automatic_except_tables = false;
  bool iterative_calculation = false;
  unsigned iteration_limit = 100;
  double iteration_delta = .001;
  bool calculate_on_save = true;
  std::vector<WordCheckbox> checkboxes;
  std::map<size_t, std::vector<size_t>> mapped_forms;
  std::map<std::string, size_t> form_bookmarks;
  bool filling_forms = false, can_change_forms_protection = false;
  bool SetCheckbox(size_t id, WordCheckboxValue value, size_t common_prefix_limit = SIZE_MAX);
  std::optional<size_t> CheckboxHistory(bool redo) const;
  static std::unique_ptr<OfficeDocument> ReadChartWorkbook(const PackageData& source, const std::string& part);
  static std::unique_ptr<OfficeDocument> OpenChartWorkbook(std::shared_ptr<const PackageData> source, std::string part);
  static std::unique_ptr<OfficeDocument> ApplyPackageAction(std::shared_ptr<const PackageData> data,
      DocumentEdits changes, DocumentEdits action);
  std::vector<WordRevision> word_revisions;
  // One-based (table serial, physical row) locations from the most recent package action.
  std::set<std::pair<size_t, int>> inserted_word_rows;
  bool can_review_insertions = false, can_review_deletions = false, can_review_paragraph_formatting = false;
  bool can_review_run_formatting = false;
  bool refresh_bound_controls = false;
  bool save_completed_calculation = false;
  std::optional<bool> original_preview;
  static std::unique_ptr<OfficeDocument> ReviewPreview(std::shared_ptr<const PackageData> source,
                                                       DocumentEdits changes, bool original);
  struct IndexEntry {
    std::vector<std::string> levels;
    Bookmark position;
    bool bold, italic;
    std::string cross_reference, range_bookmark;
    std::optional<std::string> type;
  };
  std::vector<IndexEntry> index_entries;
  std::vector<Bookmark> contents_entry_positions;
  bool can_update_index = false;
  bool can_update_contents = false, updated_contents = false;
  void RecalculateWorksheet(size_t sheet);
  void RebuildWorkbookCalculation();
  void RecalculateWorkbook(bool full = false, bool explicit_recalculation = true);
  OfficeChart ResolveSheetChart(const OfficeChart& source, bool include_hidden = false, std::vector<size_t>* source_indices = nullptr) const;
  std::array<std::optional<uint32_t>, 56> number_format_colors{};
  struct AccountingNumber {
    std::u16string prefix, value, left_space, right_space;
  };
  static std::optional<AccountingNumber> AccountingDisplay(double number, std::string_view code, bool date1904);
  std::string_view NumberFormatCode(int id) const;
  std::string_view CellFormatCode(size_t style) const;
  std::string DecimalFormatForCell(const Block& cell) const;
  static std::optional<std::string> AdjustDecimalPlaces(std::string_view code, bool increase);
  std::optional<int> InternNumberFormat(std::string code);
  std::optional<int> ToolbarNumberFormat(const Block& cell, CellFormatCommand command);
  static bool IsCalendarFormat(std::string_view code);
  static std::optional<std::u16string> FormatNumberCode(double value, std::string_view code, bool date1904);
  Calculation CalculatedValue(const Block& cell) const;
  std::optional<SheetCommand::RangeArgument> EvaluateReference(size_t sheet, const SheetCommand& command) const;
  std::optional<CellAddress> LookupOrigin(size_t sheet, CellAddress address) const;
  bool IsLookupChild(size_t sheet, CellAddress address) const { return LookupOrigin(sheet, address).has_value(); }
  CellAddress SpillExtent(size_t sheet) const;
  bool HasLookupValues() const { RefreshLookupArrays(); return !lookup_cells_.empty(); }
  void VisitLookupCells(size_t sheet, CellRange range, base::FunctionRef<void(const Block&)> visit) const;
  Calculation ScalarValue(const Block& cell, const Calculation& calculated) const;
  DifferentialStyle ConditionalStyle(const Block& cell, const Calculation& calculated = {}) const;
  std::vector<DifferentialStyle> differential_styles;
  std::string header_body_font, header_heading_font;
  std::string normal_font = "Calibri";
  double normal_font_points = 11;
  std::map<int, std::string> number_formats;
  struct ReadingFont { std::string family; int pixels; std::optional<uint32_t> color; };
  std::vector<ReadingFont> reading_fonts;
  SheetThemePalette sheet_palette{};
  std::vector<CellStyle> cell_styles;
  bool CanFormatSheetCell(size_t section) const;
  void SetCellNumberFormat(Cursor cursor, int format_id);
  void SetCellFormat(Cursor cursor, CellFormatCommand command, const CharacterFormat& font = {});
  std::vector<std::pair<std::string, std::u16string>> custom_workbook_views;
  bool applied_custom_view = false;
  size_t workbook_view_id = 0;
  int sheet_tab_ratio = 600;
  bool show_sheet_tabs = true, show_horizontal_scroll = true, show_vertical_scroll = true;
  bool can_save_workbook_view = false;
  std::optional<size_t> opening_tab_slot;
  std::optional<size_t> opening_sheet;
  std::optional<size_t> editor_sheet;  // View restored after package edits or undo.
  std::optional<gfx::Point> editor_sheet_origin;  // Unscaled viewport on that sheet.
  std::vector<size_t> visible_sheets;
  std::vector<size_t> hidden_sheets;  // Excludes veryHidden sheets.
  bool can_move_chapters = false, chapters_reordered = false;
  std::optional<size_t> ChapterPeer(size_t heading, bool forward) const;
  bool CanMoveChapter(size_t heading, size_t target) const;
  std::map<std::u16string, size_t> sheet_by_name;
  const SheetTable* TableToExtend(size_t sheet, CellAddress selection) const;
  std::map<std::u16string, SheetTable> sheet_tables;
  std::map<std::pair<size_t, std::u16string>, std::optional<SheetCommand::RangeArgument>> defined_ranges;
  // Original spelling of names declared by this workbook, indexed by scope and folded name.
  std::map<std::pair<size_t, std::u16string>, std::u16string> defined_name_spellings;
  std::map<std::pair<size_t, std::u16string>, std::string> defined_expressions;
  std::set<std::pair<size_t, std::u16string>> broken_range_names;
  struct ExternalCell { SheetValue type; std::u16string text; bool boolean; };
  using ExternalSheet = std::map<CellAddress, ExternalCell>;
  // Read-only cache IDs descend from SIZE_MAX - 1, outside the worksheet tab indices.
  std::map<size_t, std::shared_ptr<const ExternalSheet>> external_sheets;
  std::map<std::u16string, size_t> external_sheet_names;
  // Maps both sheet-local and workbook scopes to their external workbook.
  std::map<size_t, size_t> external_book_scopes;
  std::optional<SheetCommand::RangeArgument> TableRange(std::string_view expression) const;
  enum class NameStatus { kMissing, kDefined, kBroken };
  std::optional<SheetCommand::RangeArgument> DefinedRange(size_t sheet, std::string_view name, NameStatus* status = nullptr, const std::string** expression = nullptr) const;
  std::vector<WorksheetStyles> worksheet_styles;
  std::set<std::string> refresh_caches_on_open;
  std::vector<bool> sheet_locked;
  std::vector<std::vector<CellRange>> reserved_cells;

  std::shared_ptr<const PackageData> snapshot;
  std::shared_ptr<PackageData> imported_pictures;
  base::FilePath path;
  std::string digest;
  std::string format;
  std::vector<std::u16string> sections;
  std::vector<Block> blocks;
  std::vector<SlideBackground> slide_backgrounds;
  std::map<size_t, std::vector<SlidePicture>> slide_pictures;
  std::map<size_t, std::vector<SlideAction>> slide_actions;
  std::map<int, SlideCellStyle> slide_cells;
  std::map<size_t, std::vector<SlideGeometry>> slide_geometry;
  struct ShapeInfo {
    size_t section;
    std::string name, type;
    gfx::RectF bounds;
    bool title = false;
    std::string geometry;
    bool smart_art = false;
    int rotation = 0;  // Local clockwise DrawingML angle, in 1/60000 degree.
    gfx::SizeF local_size;  // Before applying the shape and group transforms.
    gfx::SizeF parent_scale{1, 1};
    std::optional<int> parent_group;
    std::optional<gfx::Point> callout_tip;
    std::optional<DrawingShadow> shadow;
    bool can_adjust_tail = false, can_set_shadow = false, outline_body = false;
    std::string morph_id;
    bool can_reorder = false;
    std::string click_target, hover_target;
    bool can_set_hyperlink = false, has_click = false;
    std::string drawing_id;  // Slide-local cNvPr id survives stacking changes.
    bool has_text_body = false;
  };
  std::map<int, ShapeInfo> slide_shapes;
  // Back-to-front XML siblings. Parent -1 is the page; child -1 reserves an unexposed layer.
  std::map<std::pair<size_t, int>, std::vector<int>> slide_layers;
  std::map<int, SlideTransformPermissions> transform_permissions;
  bool CanResizeSlideShape(int id) const {
    const auto found = transform_permissions.find(id);
    return (found != transform_permissions.end() && found->second.resize) || CanResizePicture(id);
  }
  bool CanRotateSlideShape(int id) const {
    const auto found = transform_permissions.find(id);
    return found != transform_permissions.end() && found->second.rotate;
  }
  // Only locally editable preset shapes are registered. Empty means the original fill.
  std::map<int, std::optional<uint32_t>> shape_fills;
  std::map<int, SlideAdjustments> connector_bends;
  // Offsets from the source DrawingML transform for independently movable shapes.
  std::map<int, gfx::Vector2d> shape_offsets;
  std::map<int, gfx::Size> picture_sizes;
  std::map<int, int> shape_parent_group;
  std::map<int, int> group_first_shape;
  struct SlideConnection {
    int start_shape, end_shape;
    gfx::PointF start, end;
    unsigned start_site, end_site;
    gfx::Transform parent;
  };
  std::map<int, gfx::Size> fitted_slide_sizes;
  using SiteResolver = std::function<std::optional<gfx::PointF>(unsigned, gfx::Size, const SlideAdjustments&)>;
  std::map<int, SiteResolver> slide_sites;
  using TextRectResolver = std::function<gfx::Insets(gfx::Size, const SlideAdjustments&)>;
  std::map<int, TextRectResolver> slide_text_rects;
  gfx::Insets SlideTextInsets(const Block& block, gfx::Size size) const;
  struct ResizeBasis { gfx::Vector2dF x, y; };
  std::map<int, ResizeBasis> slide_resize_bases;
  gfx::Vector2dF SlideResizeShift(const Block& block, gfx::Size fitted) const;
  gfx::PointF SlideEndpoint(const SlideConnection& connection, bool start) const;
  std::map<int, SlideConnection> slide_connections;
  gfx::Vector2d SlideOffset(int shape, const std::map<int, gfx::Vector2d>& offsets) const;
  bool MovesWith(int member, int owner) const;
  struct PictureEdit {
    gfx::Size original;
    bool resize, lock_aspect;
    gfx::Vector2dF shift_x, shift_y;
    bool Allows(gfx::Size size) const;
  };
  std::map<int, PictureEdit> picture_edits;
  bool CanResizePicture(int id) const {
    const auto edit = picture_edits.find(id);
    return edit != picture_edits.end() && edit->second.resize && !edit->second.original.IsEmpty() &&
           picture_sizes.contains(id) && size_t(id) < slide_transforms.size();
  }

  void SetPictureSize(int shape, gfx::Size size);
  gfx::Transform PictureTransform(int shape, int padding) const;
  void SetShapeOffset(int shape, gfx::Vector2d offset);
  void SetConnectorBend(int shape, const SlideAdjustments& adjustment);
  void SetShapeFill(int shape, uint32_t rgb);
  struct SlideViewSettings {
    std::string last_view;
    std::set<std::string> collapsed_slide_parts;
    std::optional<bool> thumbnails;
    std::optional<double> side_fraction, slide_height_fraction;
    double scale = 1, notes_text_scale = 1;
    gfx::Point notes_text_origin;
    bool fit = false, snap_grid = true, snap_objects = false;
    std::optional<gfx::Point> origin;
    gfx::SizeF grid{8, 8};
    bool show_guides = false;
    struct Guide { bool horizontal; int position; std::optional<uint32_t> color; };
    using Guides = std::vector<Guide>;
    std::map<size_t, std::shared_ptr<const Guides>> guides;
  } slide_view;
  std::map<int, std::string> slide_bw_modes;
  std::vector<gfx::Transform> slide_transforms;
  struct SlideEffect {
    // (-1, n) targets a category, (n, -1) a series, (-2, -2) the chart background.
    std::optional<std::pair<int, int>> chart_part;
    enum class Wipe { kNone, kLeft, kRight, kUp, kDown, kBlindsHorizontal, kBlindsVertical, kCheckerAcross, kCheckerDown };
    Wipe wipe = Wipe::kNone;
    int wipe_ms = 0, fade_ms = 0, travel_ms = 0, start_ms = 0;
    bool exit = false;
    std::optional<bool> visibility;
    bool freeze_until_next_cue = false;
    int behavior_start_ms = 0;
    struct ColorAnimation {
      enum class Target { kFill, kStroke, kText };
      Target target;
      uint32_t from, to;
      int duration;
      bool hsl, counterclockwise;
    };
    std::optional<ColorAnimation> color;
    using TextIteration = std::vector<std::pair<gfx::Range, int>>;
    std::shared_ptr<const TextIteration> text_iteration;
    int last_iteration_ms = 0;
    std::optional<gfx::Range> text_range;  // UTF-16 range within the target paragraph.
    struct Rotation {
      std::optional<double> from, to;
      double by = 0;
      int duration = 0;
    };
    std::optional<Rotation> rotation;
    struct Scale {
      gfx::PointF from, to;
      int duration = 0;
    };
    std::optional<Scale> scale;
    std::optional<gfx::PointF> transform_center;
    double shape_angle = 0;
    class PositionFormula {
     public:
      PositionFormula();
      ~PositionFormula();
      static std::shared_ptr<const PositionFormula> Parse(std::string_view text);
      std::optional<double> Evaluate(double input, const gfx::RectF& bounds, const gfx::Size& page) const;
     private:
      enum class Op { kNumber, kInput, kX, kY, kWidth, kHeight, kNegate, kSin, kCos, kAbs, kSqrt, kMin, kMax, kFloor, kCeil, kDegrees, kRadians,
                      kAdd, kSubtract, kMultiply, kDivide, kModulo, kPower };
      struct Instruction { Op op; double number = 0; };
      static constexpr size_t kLimit = 96;
      std::vector<Instruction> instructions_;
    };
    struct Position {
      int ms;
      double slide = 0, extent = 0;
      int relative = 0;  // Coefficient of the original shape center.
      bool discrete = false;
      std::shared_ptr<const PositionFormula> formula;
    };
    using Track = std::vector<Position>;
    struct Clock {
      enum Fill { kUnspecified, kHold, kRemove, kFreeze } fill = kUnspecified;
      int offset = 0, simple = 0, active = 0;
      std::optional<int> next_sibling_ms;
      bool reverse = false;
      double rate = 1, accel = 0, decel = 0;
      double local_end = -1;
      std::vector<std::pair<double, double>> time_filter;
    };
    std::shared_ptr<const std::vector<Clock>> clocks;
    int Duration() const {
      const int duration = clocks ? clocks->front().active : std::max({wipe_ms, fade_ms, travel_ms,
          color ? color->duration : 0, rotation ? rotation->duration : 0, scale ? scale->duration : 0});
      return duration + std::min(last_iteration_ms, INT_MAX - duration);
    }
    std::shared_ptr<const Track> x, y, width, height;
    enum class MotionProperty { kRotation, kScaleX, kScaleY, kSkewX, kSkewY, kShearX, kShearY, kFontSize };
    std::map<MotionProperty, std::shared_ptr<const Track>> motion_properties;
    gfx::SizeF shape_size;
    bool motion_only = false, additive_sum = false, accumulate = false;
  };
  static constexpr int kWholeShape = -1;
  static constexpr int kShapeBackground = -2;
  struct SlideAnimation { int shape, first_paragraph, last_paragraph, step; SlideEffect effect; int sequence = 0; };
  struct SlideBuild {
    std::vector<SlideAnimation> animations;
    struct VideoCue {
      int shape, sequence, step, delay;
      SlideVideoAction action = SlideVideoAction::kPlay;
      base::TimeDelta offset;
      bool full_screen;
    };
    std::vector<VideoCue> video_cues;
    std::map<int, SlideVideoClip> sounds;
    enum class Event { kNext, kPrevious, kClick, kTime };
    struct NavigationCondition { Event event; int shape, delay; };
    using Conditions = std::optional<std::vector<NavigationCondition>>;
    struct AdvancePolicy {
      bool concurrent = false, seek = false;
      Conditions previous, next;
    };
    bool has_shape_conditions = false;
    std::map<int, AdvancePolicy> advance;
    struct TriggerSequence { int steps = 0; bool restart = true, wait_for_end = false; };
    using Triggers = std::map<int, std::map<int, int>>;
    Triggers triggers, mouse_over, mouse_out;  // Shape to sequence IDs and start delays.
    std::map<int, TriggerSequence> interactive;
    int steps = 0;
  };
  std::map<size_t, SlideBuild> slide_builds;
  std::map<size_t, std::vector<SlideObjectAnimation>> slide_object_animations;
  // The final editable region in the main sequence, after any opaque timing groups.
  std::map<size_t, int> slide_animation_tail;
  struct SlideTransition {
    enum Kind { kFade, kPush, kWipe, kSplit, kCut, kCover, kPull, kWheel, kBlinds, kChecker, kDissolve, kStrips, kRandomBar, kPlus, kZoom, kCircle, kDiamond, kWedge, kMorph };
    bool bands_vertical = false;
    bool split_vertical = false, split_out = false;
    unsigned spokes = 4;
    int duration_ms = 0;
    bool through_black = false;
    Kind kind = kFade;
    gfx::Vector2d direction{-1, 0};
  };
  std::set<size_t> slides_without_click_advance;
  struct SlideSound {
    std::string part;  // An empty part stops the previous transition sound.
    bool loop = false;
  };
  std::map<size_t, SlideSound> slide_sounds;
  std::map<size_t, SlideTransition> slide_transitions;
  // Includes zero-duration effects and timing-only transitions omitted by playback.
  std::map<size_t, SlideTransitionSettings> slide_transition_settings;
  std::map<std::string, std::vector<size_t>> custom_shows;
  std::optional<std::vector<size_t>> slide_show_order;
  struct TableAlternative { std::u16string name, description; };
  std::map<size_t, TableAlternative> table_alternatives;
  std::map<size_t, std::vector<int>> word_table_grid_twips;
  struct DrawingGrid {
    int x_spacing = 180, y_spacing = 180, x_origin = 0, y_origin = 0;
    int x_every = 1, y_every = 1;
    bool use_margins = true;
    gfx::Point Snap(gfx::Point at, gfx::Point origin) const {
      auto axis = [](int value, int from, int twips) {
        return twips ? from + base::ClampRound(std::round((value - from) * 15. / twips) * twips / 15.) : value;
      };
      return {axis(at.x(), origin.x(), x_spacing), axis(at.y(), origin.y(), y_spacing)};
    }
    gfx::Point Origin(const WordSection& section, int64_t page) const {
      return use_margins ? gfx::Point(section.LeftMargin(page), section.margin_top) :
          gfx::Point(base::ClampRound(x_origin / 15.), base::ClampRound(y_origin / 15.));
    }
  } drawing_grid;
  bool read_only_recommended = false;
  uint32_t slide_pen_color = 0xffff0000, slide_laser_color = 0xffff0000;
  bool show_media_controls = true;
  bool show_animations = true, show_narration = true, use_slide_timings = true, loop_slides = false, kiosk_show = false;
  bool browse_show = false, browse_scrollbar = true;
  unsigned kiosk_restart_ms = 0;
  std::map<size_t, uint32_t> slide_advance_ms;
  struct SlideComment {
    gfx::Point anchor;
    std::shared_ptr<const WordCommentThread> comments;
    int shape = -1;
  };
  std::map<size_t, std::vector<SlideComment>> slide_comments;
  struct NotesPage {
    std::optional<gfx::Rect> slide, body;
    struct Placeholder {
      gfx::Rect bounds;
      std::shared_ptr<const std::vector<Block>> paragraphs;
      std::string kind;
    };
    std::vector<Placeholder> headers_footers;
    // A shape with a placeholder is painted using its resolved notes-page content.
    using Layer = std::variant<std::shared_ptr<const OfficeDocument>, std::string>;
    std::vector<Layer> layers;
  };
  gfx::Size notes_paper{720, 960};
  NotesPage default_notes_page;
  bool print_hidden_slides = false, frame_printed_slides = false;
  enum class SlidePrintColor { kColor, kGray, kBlackWhite } slide_print_color = SlidePrintColor::kColor;
  int handout_slides_per_page = 6;
  using HandoutLayer = std::variant<std::shared_ptr<const OfficeDocument>, NotesPage::Placeholder>;
  std::vector<HandoutLayer> handout_layers;
  std::map<size_t, NotesPage> notes_pages;
  std::map<size_t, std::shared_ptr<const std::vector<Block>>> speaker_notes;
  bool can_manage_slides = false;
  std::map<size_t, std::u16string> slide_names;
  std::set<size_t> hidden_slides;
  std::map<std::string, size_t> slide_by_part;
  std::map<size_t, std::vector<std::u16string>> slide_field_values;
  struct CommentRange { std::optional<Bookmark> start, end; };
  std::map<std::string, CommentRange> comment_ranges;
  std::map<std::string, std::shared_ptr<const WordCommentThread>> word_comments;
  std::map<std::string, Bookmark> bookmarks, bookmark_ends;
  std::map<std::string, std::pair<int, int>> bookmark_columns;
  void RefreshWordTableAggregates(const std::set<size_t>& tables);
  std::optional<std::u16string> BookmarkText(const std::string& name, bool note_mark_only = false) const;
  std::string word_zoom_mode;
  std::optional<uint32_t> word_background;
  bool hide_word_page_space = false;
  bool shade_word_forms = true;
  std::optional<int> word_zoom_percent;
  int paper_width = 816;
  int paper_height = 1056;
  std::map<std::string, ParagraphFormat> paragraph_styles;
  std::map<std::string, std::string> paragraph_style_bases, character_style_names;
  std::map<std::string, int> paragraph_style_levels;
  std::map<std::string, std::string> paragraph_style_names, linked_character_styles;
  std::set<std::string> auto_redefine_styles;
  std::vector<std::string> quick_styles, other_styles;
  std::map<std::pair<int, int>, ListLevel> list_levels;
  ParagraphFormat default_word_paragraph;
  bool even_headers = false;
  bool original_even_headers = false;
  bool track_revisions = false;
  bool word_comments_protected = false;
  bool track_formatting = true;
  bool reliable_page_fields = true;
  std::vector<WordSection> word_sections;
  std::map<std::string, std::vector<Block>> word_stories;
  std::map<NoteKey, std::u16string> editable_note_text;
  // Alternating plain text and hyperlink captions in document order.
  std::map<NoteKey, std::vector<std::u16string>> linked_note_sections;
  std::vector<Block> footnote_paragraphs;
  // Ordinary and continuation separator stories, indexed into footnote_paragraphs.
  std::array<std::pair<size_t, size_t>, 2> footnote_separators{};
  std::array<std::pair<size_t, size_t>, 2> endnote_separators{};
  std::pair<size_t, size_t> footnote_continuation_notice{}, endnote_continuation_notice{};
  std::map<int, std::pair<size_t, size_t>> footnote_ranges;

 private:
  struct ScriptParagraph {
    std::vector<Run> runs;
    ParagraphFormat format;
    ParagraphPatch patch;
    std::vector<WordPositionTab> tabs;
    std::optional<WordShading> cell_fill;
    std::optional<uint32_t> edited_cell_fill;
    std::optional<Block::CellAlignment> edited_cell_alignment;
    std::optional<std::vector<std::string>> link_targets;
    void Swap(Block& block);
  };
  struct Change {
    Cursor before;
    Cursor after;
    std::vector<Run> previous;
    std::vector<Run> next;
    uint64_t revision = 0;
    size_t first_block = 0;
    std::map<size_t, std::pair<PageGeometry, PageGeometry>> pages;
    std::map<SheetTrack, double> previous_auto_sizes;
    std::optional<SheetTrack> resized_track;
    std::map<SheetTrack, std::pair<double, bool>> script_sizes;
    std::optional<size_t> previous_cell_style;
    std::optional<std::pair<int, gfx::Vector2d>> shape_offset;
    std::optional<std::pair<int, gfx::Size>> picture_size;
    std::optional<std::pair<int, std::optional<uint32_t>>> shape_fill;
    std::optional<std::pair<int, SlideAdjustments>> connector_bend;
    std::vector<std::pair<size_t, WordCheckboxValue>> form_changes;
    std::vector<std::u16string> added_worksheets;
    double previous_size = 0;
    bool previous_size_overridden = false;
    bool sheet_structure = false;
    std::optional<std::pair<size_t, CellAddress>> sheet_cell;
    std::string story_part;
    std::optional<StorySetup> setup;
    std::vector<Block> old_paragraphs;
    std::vector<Block> new_paragraphs;
    std::optional<std::pair<std::string, std::string>> alignment;
    std::map<size_t, ScriptParagraph> script;
    ScriptStories script_stories;
    std::map<size_t, std::vector<Block>> inserted;
    ScriptCells script_cells;
    uint64_t cell_value_revision = 0;
    bool IsScript() const { return script_stories.enable_even_headers || !script_stories.bindings.empty() || !script.empty() || !script_stories.parts.empty() || !inserted.empty(); }
  };
  void ReplaceParagraphs(size_t first, size_t count, const std::vector<Block>& paragraphs);
  void BindStory(const std::string& part, const StorySetup& setup, bool create);
  std::map<std::string, StorySetup> new_stories_;
  void SwapScript(Change& edit, bool forward);
  void SwapSheetCells(ScriptCells& cells);
  void FitCellTrack(const Block& cell, Change& change);
  void GrowBestFitColumn(const Block& cell, Change& change);
  void SwapShapeOffset(Change& change);
  void SwapAutoSizes(Change& change);
  void SwapTrackSize(SheetTrack track, double& previous_size, bool& previous_size_overridden);
  void SwapScriptSizes(Change& change);
  void ApplyFormulaNumberFormat(Block& cell, const SheetCommand& formula);
  size_t InternCellStyle(size_t original, CellStyle style);
  std::map<CellStyleEdit, size_t> derived_cell_styles_;
  void AppendWorksheet(const std::u16string& name);
  size_t added_worksheets_ = 0;
  uint64_t CellValueRevision() const {
    return script_revision_.value_or(position_ ? history_[position_ - 1].cell_value_revision : 0);
  }
  void Record(Change change);
  void RecalculateAfterEdit(uint64_t previous_revision);
  void RefreshStoredFormulaCaches(ParagraphEdits& edits) const;
  struct TableCalculation {
    std::unique_ptr<OfficeDocument> workbook;
    std::vector<size_t> producers;
    std::map<DocumentEdits::CellKey, Calculation> published;
    std::map<DocumentEdits::CellKey, size_t> pending;
  };
  struct TableScenario {
    const TableCalculation& tables;
    std::map<DocumentEdits::CellKey, Calculation> inputs;
    size_t& visits;
  };
  void RefreshLookupArrays(bool force = false, bool explicit_recalculation = false,
                           const TableScenario* scenario = nullptr, std::optional<size_t> only_sheet = {}) const;
  struct ParsedCellFormula {
    std::u16string text;
    std::optional<SheetCommand> command;
  };
  struct FormulaSyntax { SheetCommand command; CellRange origins; };
  mutable base::LRUCache<std::pair<size_t, std::u16string>, FormulaSyntax> formula_syntax_{256};
  mutable base::LRUCache<DocumentEdits::CellKey, ParsedCellFormula> parsed_formulas_{8192};
  mutable std::optional<uint64_t> lookup_revision_;
  mutable std::optional<std::set<DocumentEdits::CellKey>> lookup_candidates_;
  mutable std::map<DocumentEdits::CellKey, CellRange> sequence_ranges_;
  mutable std::map<DocumentEdits::CellKey, DocumentEdits::LookupArray> lookup_arrays_;
  mutable std::map<DocumentEdits::CellKey, CellAddress> lookup_owners_;
  mutable std::map<DocumentEdits::CellKey, std::string> lookup_expressions_;
  // Empty values hide retired cached cells until the next save.
  mutable std::map<DocumentEdits::CellKey, Calculation> lookup_cells_;
  using FormulaCell = DocumentEdits::CellKey;
  void RecalculateOnOpen();
  void CalculateWorkbook(bool opening, bool full = false, std::optional<size_t> only_sheet = {},
                         const std::set<FormulaCell>* candidates = nullptr);
  struct DependencyIndex {
    std::map<FormulaCell, std::vector<FormulaCell>> direct;
    using RangeKey = std::pair<CellAddress, CellAddress>;
    std::map<size_t, std::map<RangeKey, std::vector<FormulaCell>>> ranges;
    std::set<FormulaCell> always;
    struct ComputedRange {
      FormulaCell user;
      SheetCommand::Subexpression expression;
      CellRange envelope;
    };
    std::map<size_t, std::vector<ComputedRange>> computed;
    bool volatile_on_open = false;
  };
  std::unique_ptr<DependencyIndex> dependencies_;
  mutable std::optional<uint64_t> dirty_revision_;
  mutable std::set<FormulaCell> dirty_formulas_;
  mutable bool all_formulas_dirty_ = false;
  void IndexFormulaDependencies(bool include_edits = false);
  bool CollectDirtyFormulas(size_t first_change, std::set<FormulaCell>& dirty) const;
  bool FormulaNeedsCalculation(const Block& cell) const;
  std::optional<std::pair<size_t, uint64_t>> last_calculation_;
  struct HeldCalculation {
    FormulaResult result;
    uint64_t revision;
  };
  std::map<std::pair<size_t, std::string>, HeldCalculation> held_calculations_;
  // At the opening revision a stored formula is identified by its source cell.
  std::map<size_t, Calculation> opened_formula_results_;
  bool calculation_flags_changed_ = false;
  std::optional<uint64_t> fully_calculated_revision_;
  uint64_t calculation_generation_ = 0, saved_calculation_generation_ = 0;
  const FormulaResult* HeldResult(const Block& cell, const SheetCommand& command) const;
  std::optional<SheetCommand> CellCommand(const Block& cell) const;
  Calculation OriginalResult(const Block& cell) const;
  std::optional<SheetCommand> ParseSheetFormula(std::u16string_view text, size_t sheet, CellAddress target) const;
  double CalculationDateTime() const;
  mutable std::map<size_t, uint64_t> random_seeds_;
  mutable std::optional<std::pair<uint64_t, double>> calculation_date_time_;
  struct FormulaResults {
    // Populated only while publishing spills. A reader can yield to an anchor
    // reached indirectly through another cell or a cross-sheet formula.
    std::map<FormulaCell, size_t> pending_spills;
    const std::map<FormulaCell, CellRange>* sequence_footprints = nullptr;
    const std::map<FormulaCell, size_t>* pending_tables = nullptr;
    std::map<size_t, CellRange> spill_input_bounds;
    std::optional<size_t> required_spill;
    std::optional<size_t> only_sheet;
    bool use_clean_caches = false, simulating_table = false;
    unsigned iteration_depth = 0;
    std::map<std::pair<size_t, CellAddress>, Calculation> cells;
    struct LookupIndex {
      std::map<SheetOperand, int> first_match;
      // The first maximum above a query identifies where a forward scan stops.
      struct Approximate {
        std::vector<std::pair<SheetOperand, int>> maxima;
        int scanned = -1, previous = -1;
      };
      std::array<Approximate, 2> ordered;  // Numeric and case-folded text keys.
      int last_scanned = -1;
      bool scanning = false;
    };
    std::map<std::tuple<size_t, CellAddress, CellAddress, bool>, LookupIndex> lookups;
    size_t lookup_entries = 0;
  };
  mutable std::map<std::tuple<size_t, size_t, int>, std::optional<FormulaSyntax>> conditional_syntax_;
  struct ConditionalExpression {
    uint64_t revision, generation;
    Calculation value;
  };
  // Imported rules stay in priority order for the lifetime of this workbook.
  using ConditionalKey = std::tuple<size_t, size_t, CellAddress, int>;
  mutable base::LRUCache<ConditionalKey, ConditionalExpression> conditional_expressions_{8192};
  mutable FormulaResults displayed_results_;
  mutable std::optional<uint64_t> displayed_revision_;
  mutable std::pair<uint64_t, uint64_t> link_revision_{};
  mutable base::LRUCache<FormulaCell, std::optional<WorksheetStyles::Hyperlink>> formula_links_{2048};
  Calculation EvaluateForDisplay(size_t section, const SheetCommand& command) const;
  std::optional<double> EvaluateWordExpression(const WordTableAggregate& formula,
      base::FunctionRef<std::optional<double>(const WordTableAggregate::Operand&)> resolve,
      base::FunctionRef<std::optional<double>(const WordTableInputs&, const std::vector<std::optional<double>>&)> evaluate_group) const;
  Calculation Evaluate(size_t section, const SheetCommand& command) const;
  struct PendingCell { size_t sheet; CellAddress address; std::optional<SheetOperand> value; std::optional<std::string> error; };
  Calculation EvaluateSheetFormula(size_t section, const SheetCommand& command,
      FormulaResults& results, size_t& visits, bool force, const PendingCell* pending = nullptr,
      DocumentEdits::LookupArray* spill = nullptr,
      std::optional<SheetCommand::RangeArgument>* reference = nullptr, std::string* hyperlink = nullptr) const;
  bool CalculateDataTable(size_t sheet, const WorksheetStyles::DataTable& table, FormulaResults& results,
                          size_t& visits, DocumentEdits::LookupArray& output, TableCalculation& tables) const;
  bool CalculateCircularGroup(FormulaCell pivot, FormulaResults& results, size_t& visits,
                              bool force, const PendingCell* pending) const;
  std::vector<Change> history_;
  size_t position_ = 0;
  std::optional<std::pair<size_t, CellAddress>> transient_blank_;
  std::optional<uint64_t> script_revision_;
  uint64_t next_table_id_ = 0;
  size_t next_cell_id_ = kMaxDocumentBlocks;
  uint64_t next_revision_ = 0;
  uint64_t saved_revision_ = 0;
};

}  // namespace croffice
#endif
