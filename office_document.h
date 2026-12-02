#ifndef CROFFICE_OFFICE_DOCUMENT_H_
#define CROFFICE_OFFICE_DOCUMENT_H_

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "base/files/file_path.h"
#include "base/functional/function_ref.h"
#include "base/functional/callback.h"
#include "base/containers/flat_map.h"
#include "base/containers/span.h"
#include "crOffice/engine/sheet_commands.h"
#include "crOffice/engine/word_format.h"
#include "third_party/skia/include/core/SkBitmap.h"
#include "third_party/skia/include/core/SkPicture.h"
#include "third_party/skia/include/core/SkPath.h"
#include "ui/gfx/range/range.h"
#include "ui/gfx/geometry/rect.h"
#include "ui/gfx/geometry/rect_f.h"
#include "ui/gfx/geometry/transform.h"
#include "ui/gfx/geometry/insets.h"
#include "ui/gfx/geometry/point_f.h"

namespace re2 { class RE2; }

namespace croffice {

// Offsets in the decoded base text. The index identifies the original rPh
// element, including when several cells share a string table entry.
struct PhoneticSpan {
  size_t index;
  size_t start;
  size_t end;
  bool operator==(const PhoneticSpan&) const = default;
};

enum class CellInputType { kBlank, kText, kNumber, kBoolean, kFormula };

// An XML-ineligible prefix distinguishes an external target from a Word bookmark name.
inline constexpr char kExternalLink = '\x1f';

struct WordCaptionField {
  std::string target, format;
  size_t cached_length = 0;
  int heading = 0;
  std::optional<int> reset;
  bool repeat = false, hide = false, locked = false;
  bool style_ref = false, number_only = false, last_on_page = false;
};

struct DrawingShadow {
  float x = 0, y = 0, blur = 0;
  uint32_t color = 0;
  bool rotate = true;
  bool operator==(const DrawingShadow&) const = default;
};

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
  bool korean_language = false;
  bool chinese_language = false;
  bool chinese_charset = false;
  std::optional<bool> sheet_bold, sheet_italic;
  std::optional<bool> sheet_underline, sheet_strike;
  enum class Underline { kNone, kSingle, kDouble, kWords };
  static std::optional<Underline> ParseUnderline(std::string_view value);
  static std::string_view UnderlineName(Underline value);
  Underline underline = Underline::kNone;
  enum class LinePattern { kSolid, kHeavy, kDotted, kDashed, kLongDash, kDotDash, kDotDotDash, kWavy, kDoubleWave };
  bool heavy_underline = false;
  LinePattern slide_underline = LinePattern::kSolid;
  bool small_caps = false, all_caps = false;
  bool double_strike = false;
  float tracking = 0;  // Extra advance in CSS pixels per character cluster.
  bool strike = false;
  std::optional<uint32_t> highlight;
  bool hidden = false;
  bool drawing_text = false;
  bool complex_script = false;
  bool rtl = false;
  // New text in an empty paragraph can take its direct properties from the mark.
  enum class Properties { kLeaf, kMark, kParagraphStyle };
  Properties properties = Properties::kLeaf;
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
  int kerning_threshold = 0;  // Hundredths of a point.
  std::vector<PhoneticSpan> phonetics;  // Stored on the first spreadsheet run.
  enum class FieldNumber { kDefault, kArabic, kUpperRoman, kLowerRoman };
  FieldNumber field_number = FieldNumber::kDefault;
  bool toc_page = false, missing_field_separator = false;
  static constexpr uint32_t kFormShadeRGB = 0xdbdbdb;
  bool form_shading = false;
  bool field_content = false;
  // Cached result spans share the field length so the last span can grow on refresh.
  std::shared_ptr<const size_t> text_reference;
  size_t reference_offset = 0;
  bool dirty_page_field = false;
  enum class SectionField { kNone, kNumber, kPages };
  SectionField section_field = SectionField::kNone;
  unsigned field_min_digits = 0;
  bool story_suffix = false;
  std::shared_ptr<const WordCaptionField> caption;
  bool caption_continuation = false;
  std::optional<std::u16string> sequence_result;
  std::string field_code;
  std::string field_target;
  size_t origin = 0;
  int bookmark_link = -1;
  std::optional<uint32_t> rgb;
  // Explicit spreadsheet input keeps a literal "=..." or "001" distinct from a formula or number.
  std::optional<CellInputType> input_type;
  bool cleared_cell = false;
  std::string symbol_font;
  bool source_break = false;
  enum class Clear { kNone, kLeft, kRight, kAll };
  Clear break_clear = Clear::kNone;
  bool hard_page_break = false;
  bool column_break = false;
  std::optional<DrawingShadow> shadow, inner_shadow;
  bool operator==(const Run&) const = default;
};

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
  bool Apply(Run& run, std::u16string_view text) const;
  bool operator==(const CharacterFormat&) const = default;
};

inline constexpr size_t kMaxDocumentBlocks = 200000;

struct PackageData;
using WordFieldValues = std::map<std::pair<size_t, size_t>, std::u16string>;
struct WordSection;
struct WordShapeAnchor {
  bool center_x = false;
  bool center_y = false;
  bool relative_to_margin = false;
  enum class Origin { kPage, kMargin, kColumn, kParagraph };
  Origin horizontal = Origin::kPage, vertical = Origin::kPage;
  gfx::Vector2d Offset(const WordSection& page, gfx::Rect paragraph = {}, int64_t number = 1) const;
};

struct WordPolygon {
  std::vector<gfx::PointF> points;
  uint32_t color;
  WordShapeAnchor anchor;
  SkPath path, line_ends;
  std::optional<uint32_t> stroke;
  float stroke_width = 1;
};

struct WordGrid {
  enum class Characters { kNone, kSpacing, kSnap };
  Characters characters = Characters::kNone;
  float line_pitch = 0;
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
  enum Pattern { kClear, kPercent, kHorizontal, kVertical, kDown, kUp, kCross, kDiagonalCross };
  uint32_t background = 0xffffff;
  uint32_t foreground = 0;
  Pattern pattern = kClear;
  int coverage = 0;  // Percentage or line thickness in an eight-pixel tile.
  bool operator==(const WordShading&) const = default;
};

struct WordFrame {
  int width = 0, height = 0, x = 0, y = 0, horizontal_space = 0, vertical_space = 0;
  std::string horizontal, vertical, x_align, y_align, wrap, height_rule;
  std::map<std::string, std::string> properties;
  bool operator==(const WordFrame&) const = default;
};

struct WordFonts;
struct ParagraphFormat {
  std::shared_ptr<const WordFonts> embedded_fonts;
  std::shared_ptr<const WordFrame> frame;
  int outline = 9;
  bool heading_style = false;
  std::optional<WordShading> paragraph_fill;
  std::shared_ptr<const ParagraphBorders> paragraph_borders;
  bool mirror_indents = false;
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
  bool auto_hyphenation = false, suppress_hyphens = false, hyphenate_caps = true;
  bool break_latin_words = false, relax_east_asian_breaks = false, hang_punctuation = false;
  enum class Compression { kNone, kPunctuation, kPunctuationAndKana };
  Compression compression = Compression::kNone;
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
  int list_tab = 0;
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
  std::map<int, TabStop> tabs;  // Keyed by document twips from the leading margin.
  int default_tab = 0;
  char16_t decimal_symbol = u'.';
  int right_tab = 0;
  TabStop::Leader right_leader = TabStop::Leader::kNone;
};

struct ListLevel {
  int start = 0;
  int restart = -1;
  std::string format;
  std::u16string pattern;
  bool legal = false;
};

struct WordMatrix {
  struct Term {
    enum Kind { kText, kBar, kNoBar, kLinear, kSkewed, kScript, kRadical, kDelimiter, kMatrix, kNary, kFunction, kAccent } kind = kText;
    std::u16string text;
    std::string family;
    bool alignment_point = false;
    std::u16string open, separator, close;
    bool grow = true, stacked_limits = false;
    enum class Justification { kLeft, kCenter, kRight };
    std::map<size_t, Justification> column_ends;
    std::vector<std::vector<std::vector<Term>>> rows;
    std::vector<Term> numerator, denominator, base, sub, sup, degree;
  };
  using Cell = std::vector<Term>;
  Cell expression;
  std::vector<Cell> display_lines;
  std::string family, justification;
  std::shared_ptr<const WordFonts> fonts;
  int font_size = 0;
  std::optional<uint32_t> rgb;
};

struct WordComment {
  std::u16string author, text;
  size_t depth = 0;
};
using WordCommentThread = std::vector<WordComment>;

struct WordFormChoices {
  bool dropdown = false, text_input = false;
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
  int size = 16;
  std::array<std::string, 2> fonts;
  std::vector<std::u16string> labels;
};

struct WordCheckboxValue {
  bool enabled = true, default_checked = false;
  std::optional<bool> checked;
  size_t selection = 0;
  std::u16string text;
  bool value() const { return checked.value_or(default_checked); }
  bool operator==(const WordCheckboxValue&) const = default;
};

struct WordCheckbox {
  WordCheckboxValue original, current;
  size_t source_block;
  bool fillable;
  std::shared_ptr<const WordFormChoices> choices;
  bool Allows(const WordCheckboxValue& next, bool filling) const {
    if (choices) {
      if (!current.enabled || next.enabled != current.enabled ||
          next.default_checked != current.default_checked) return false;
      if (choices->text_input)
        return filling && fillable && current.selection == next.selection && current.checked == next.checked &&
               choices->TextLimit(next.text) == next.text.size();
      if (choices->dropdown)
        return filling && fillable && next.checked == current.checked && next.selection < choices->labels.size();
      return next.selection == current.selection && next.checked.has_value();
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
  float opacity = 1;
  std::optional<std::array<uint32_t, 2>> duotone;
  std::string comment_id;
  std::shared_ptr<const WordCommentThread> comment;
  std::shared_ptr<const OfficeChart> chart;
  std::shared_ptr<const OfficeDocument> diagram;
  gfx::Insets effect_extent;
};

struct FloatingPicture {
  enum class Wrap { kNone, kSquare, kTopBottom, kTight, kThrough };
  std::vector<gfx::PointF> contour;  // Fractions of the anchored drawing extent.
  struct Axis {
    std::string relative, align;
    int offset = 0;
  };
  InlinePicture image;
  Axis horizontal, vertical;
  Wrap wrap = Wrap::kNone;
  std::string wrap_side;
  gfx::Insets distance;
  bool behind = false;
  unsigned order = 0;
  gfx::Rect Bounds(const WordSection& section, int64_t page_number, gfx::Rect column, int anchor_y) const;
};

struct SlideGradient {
  std::vector<std::pair<float, uint32_t>> stops;
  double angle = 0;
  bool scaled = false;
  bool rotate_with_shape = true;
  enum class Path { kLinear, kCircle, kRectangle, kShape };
  Path path = Path::kLinear;
  gfx::RectF focus{.5f, .5f, 0, 0};
};

struct DrawingLinePattern {
  enum class Dash { kSolid, kDot, kDash, kLongDash, kDashDot, kLongDashDot, kLongDashDotDot, kSystemDash, kSystemDot, kSystemDashDot, kSystemDashDotDot };
  Dash preset = Dash::kSolid;
  enum class Join { kDefault, kRound, kBevel, kMiter };
  std::vector<float> intervals;  // Alternating lengths in units of the line width.
  Join join = Join::kDefault;
  float miter = 4;
};

enum class TextOverflow { kClip, kEllipsis, kOverflow };

struct OfficeChart {
  using Reference = std::optional<SheetCommand::RangeArgument>;
  Reference title_source;
  struct TextStyle {
    std::string family;
    int pixels = 0;
    bool bold = false, italic = false;
    uint32_t color = 0;
    float rotation = 0;
    std::optional<TextOverflow> overflow;
  };
  struct Stroke {
    bool visible = true;
    float width = 1;
    uint32_t color = 0xff808080;
    DrawingLinePattern dash;
  };
  Stroke category_axis_line, value_axis_line, category_grid_line, value_grid_line;
  TextStyle text_style, title_style, category_style, value_style;
  enum class Blanks { kGap, kSpan, kZero };
  Blanks blanks = Blanks::kGap;
  bool visible_only = true, category_grid = false, source_linked = true, date1904 = false;
  std::string axis_format, category_format;
  bool category_source_linked = true;
  bool default_categories = false;

  struct Series {
    std::u16string name;
    uint32_t rgb;
    size_t plot_group = 0;
    std::vector<std::optional<double>> values;
    bool marker = false, draw_line = true, marker_filled = true, marker_outlined = true;
    float line_width = 1, marker_outline_width = 1;
    uint32_t marker_fill = 0, marker_outline = 0;
    std::string marker_symbol;
    int marker_size = 6;
    Reference name_source, category_source, value_source;
    std::vector<uint32_t> slice_colors;
    std::set<size_t> nonnumeric;
    std::string source_format;
  };
  std::vector<Series> series;
  std::vector<std::u16string> categories;
  std::u16string title, description;
  enum class LegendPosition { kLeft, kRight, kTop, kBottom, kTopRight };
  LegendPosition legend_position = LegendPosition::kRight;
  bool legend_overlay = false;
  bool reverse_categories = false, reverse_values = false, legend = false, grid = false;
  bool pie = false;
  int first_slice_angle = 0;
  bool line = false, vertical = false, between_categories = true;
  enum class Tick { kNone, kIn, kOut, kCross };
  Tick category_tick = Tick::kNone, value_tick = Tick::kNone;
  enum class Grouping { kClustered, kStacked, kPercentStacked };
  struct PlotGroup {
    std::string category_axis, value_axis;
    bool line, secondary;
    Grouping grouping;
    int gap, overlap;
  };
  std::vector<PlotGroup> groups;
  struct SecondaryAxis {
    std::optional<double> minimum, maximum, major_unit, log_base;
    std::string format;
    bool reversed = false, source_linked = true;
  };
  std::optional<SecondaryAxis> secondary_axis;
  Grouping grouping = Grouping::kClustered;
  std::optional<double> minimum, maximum, major_unit, log_base;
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

struct SlideGeometry {
  enum class Kind { kRectangle, kRoundedRectangle, kEllipse, kLine, kTriangle, kDiamond, kRightArrow, kLeftArrow, kUpArrow, kDownArrow, kLeftRightArrow,
                    kSun, kHexagon, kParallelogram, kTrapezoid, kChevron, kDelay, kPie, kCallout, kActionNext, kActionPrevious, kActionHome };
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
  std::shared_ptr<const SlideGradient> group_gradient;
  gfx::SizeF group_extent;
  gfx::Transform group_to_local;
  std::optional<WordShading> pattern_fill;
  struct Path { SkPath contour; bool fill, stroke; };
  std::vector<Path> paths;
  std::shared_ptr<const OfficeChart> chart;
  std::shared_ptr<const SlidePictureFill> picture_fill;
  float corner = .16667f;
  std::optional<DrawingShadow> shadow, inner_shadow;
  std::optional<uint32_t> contour_color;
  struct Surface {
    float bevel_width = 0, bevel_height = 0;
    float back_width = 0, back_height = 0;
    bool soft_round = false;
    float depth_x = 0, depth_y = 0;
    float light_x = 0, light_y = -1;
    std::optional<uint32_t> side_color;
  };
  std::optional<Surface> surface;
  float contour_width = 0;
  bool group_frame = false, bent_connector = false;
};

struct SlideCellStyle {
  struct Edge {
    std::optional<uint32_t> color = 0xffcccccc;
    float width = 1;
    SlideGeometry::DashPattern dash;
  };
  std::optional<uint32_t> fill;
  // Left, right, top, bottom, top-left to bottom-right, bottom-left to top-right.
  std::array<Edge, 6> edges = {Edge{}, Edge{}, Edge{}, Edge{}, Edge{std::nullopt}, Edge{std::nullopt}};
};

struct SlideBackground {
  uint32_t base_color = 0xffffffff;
  SlideGradient gradient;
  SlidePictureFill image;
};

struct SlideAction {
  int shape;
  gfx::Size size;
  std::string target;
  std::u16string name, tooltip;
};

struct SlidePicture {
  InlinePicture image;
  int shape;
  std::string svg_part;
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

struct Block : ParagraphFormat {
  std::u16string paragraph_number;
  WordGrid word_grid;
  ParagraphPatch paragraph_patch;
  std::vector<WordPositionTab> position_tabs;
  bool merge_covered = false;
  size_t cell_style = 0;
  std::optional<size_t> original_cell_style;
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
  bool editable = true;
  // Drawing-only restrictions prohibit inline text edits but allow replacing
  // an entire header/footer binding after explicit confirmation.
  bool replaceable_story_drawing = false;
  std::optional<WordShading> cell_fill;
  uint32_t ParagraphPaper() const { return paragraph_fill ? paragraph_fill->background : cell_fill ? cell_fill->background : 0xffffff; }
  std::vector<InlinePicture> pictures;
  std::vector<FloatingPicture> floating_pictures;
  size_t float_anchor = 0;
  bool starts_footnote = false;
  bool endnote_paragraph = false;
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
  int table_indent = 0;
  int table_id = -1;
  bool repeat_header = false;
  bool keep_row = false;
  int row_min_height = 0;
  int row_exact_height = 0;
  bool merge_ends_exact = false;
  int merge_end_row = -1;
  std::optional<size_t> merge_anchor;
  enum class CellAlignment { kTop, kCenter, kBottom };
  CellAlignment cell_alignment = CellAlignment::kTop;
  std::vector<WordPolygon> polygons;
  bool floating_text = false;
  TextOverflow shape_overflow = TextOverflow::kOverflow;
  bool bottom_anchor = false, center_anchor = false;
  WordShapeAnchor shape_anchor;
  bool continues_paragraph = false;
  std::optional<std::vector<size_t>> fragment_hyphens;
  bool slide_table_cell = false;
  bool slide_fixed = false;
  bool wrap_text_in_shape = true;
  bool fit_shape_to_text = false;
  std::optional<bool> slide_rtl;
  int slide_shape_link = -1;
  std::string slide_font_alignment;
  bool slide_compatible_spacing = false;
  bool slide_anchor_center = false;
  bool slide_upright = false;
  float slide_text_rotation = 0;
  int slide_columns = 1, slide_column_gap = 0;
  bool slide_rtl_columns = false;
  std::optional<uint32_t> slide_bullet_color;
  int slide_bullet_pixels = 0;
  double slide_bullet_scale = 1;
  std::optional<InlinePicture> slide_bullet_image;
  enum class TextDirection { kHorizontal, kClockwise, kCounterclockwise, kEastAsian, kOther };
  TextDirection slide_direction = TextDirection::kHorizontal;
  gfx::Insets slide_insets = gfx::Insets::VH(5, 10);
  double slide_font_scale = 1;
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
  std::vector<Run> original;
  std::vector<Run> runs;
  std::u16string Text() const;
  std::vector<Run> RunsWithText(gfx::Range before, gfx::Range after, std::u16string_view text,
                                const CharacterFormat* typing = nullptr) const;
  const Run& TypingAt(size_t offset) const;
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
};

struct BlockEdit {
  std::optional<std::pair<size_t, CellAddress>> new_cell;
  std::optional<gfx::Size> slide_size;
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
};

struct TocUpdate {
  bool entire = false;
  std::vector<std::u16string> pages;
  std::map<std::pair<std::string, Run::FieldNumber>, std::u16string> bookmark_pages;
};

enum class CellFormatCommand {
  kBold, kItalic, kUnderline, kLeft, kCenter, kRight, kTop, kMiddle, kBottom,
  kWrap, kGeneral, kPercent, kDecimal, kDate, kFont, kFill
};

struct CellFontEdit {
  std::optional<bool> bold, italic, underline;
  std::string family;
  std::optional<double> points;
  std::optional<uint32_t> color;
  auto operator<=>(const CellFontEdit&) const = default;
};

struct CellStyleEdit {
  size_t original;
  std::optional<int> number;
  CellFontEdit font;
  std::optional<bool> wrap;
  std::optional<uint32_t> fill;
  std::string horizontal, vertical;
  auto operator<=>(const CellStyleEdit&) const = default;
};

struct SheetValueFilter {
  size_t sheet;
  CellAddress header;
  std::optional<std::u16string> value;  // Missing clears the column. A value toggles membership, including blanks.
};

struct DocumentEdits {
  bool enable_even_headers = false;
  std::optional<SheetValueFilter> filter;
  std::optional<std::pair<size_t, CellAddress>> extend_table;
  bool refresh_pivots = false;
  std::optional<TocUpdate> toc;
  std::optional<std::pair<size_t, std::string>> paragraph_style;
  std::optional<bool> accept_insertions, accept_deletions, accept_paragraph_formatting;
  std::optional<bool> accept_run_formatting;
  std::optional<bool> forms_protection;
  std::map<size_t, WordCheckboxValue> checkboxes;
  size_t added_worksheets = 0;
  struct WorkbookTabs {
    size_t active, first;
    bool operator==(const WorkbookTabs&) const = default;
  };
  std::optional<WorkbookTabs> workbook_tabs;
  std::map<size_t, CellAddress> sheet_selections;
  std::set<SheetTrack> automatic_column_sizes;
  std::map<SheetTrack, double> track_sizes;
  // Preserve the source XF and override only the properties edited by the user.
  std::map<std::pair<size_t, CellAddress>, CellStyleEdit> cell_formats;
  std::map<int, gfx::Vector2d> shape_offsets;
  std::map<int, uint32_t> shape_fills;
  std::map<std::string, StorySetup> new_stories;
  ParagraphEdits blocks;
  std::map<std::string, ParagraphEdits> stories;
  // A shared story may require different results in different sections.
  std::map<std::string, std::map<std::pair<size_t, size_t>, std::optional<std::u16string>>> section_page_results;
  std::map<size_t, PageGeometry> pages;
  bool empty() const { return !enable_even_headers && !accept_run_formatting && !accept_insertions && !accept_deletions && !accept_paragraph_formatting && !filter && !extend_table && !refresh_pivots && !toc && !paragraph_style && !forms_protection && checkboxes.empty() && !added_worksheets && !workbook_tabs && sheet_selections.empty() && track_sizes.empty() && cell_formats.empty() && shape_offsets.empty() && shape_fills.empty() && blocks.empty() && stories.empty() && pages.empty() && new_stories.empty(); }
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
};

struct WordSection {
  WordGrid grid;
  bool grid_in_tables = false;
  bool protected_for_forms = true;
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
  std::string type;
  std::map<std::string, std::string> headers;
  std::map<std::string, std::string> footers;
};

std::u16string WordNumber(int64_t number, std::string_view format);

struct CellDataBar {
  uint32_t color;
  double fraction;
  bool show_value;
  bool rtl;
};

struct CellIcon {
  enum Family { kArrows, kQuarters, kSymbols, kLights };
  Family family;
  int level;
  bool show_value, rtl;
};

struct DifferentialStyle {
  std::optional<CellDataBar> bar;
  struct NumberFormat { int id; std::string code; };
  std::optional<NumberFormat> number_format;
  std::optional<uint32_t> fill, foreground;
  std::optional<bool> bold, italic;
  std::string horizontal, vertical;
  std::optional<bool> wrap, strike, underline;
  std::string font_family;
  int font_size = 0;
  std::optional<CellIcon> icon;
};

struct CellStyle {
  DifferentialStyle appearance;
  bool explicit_font_color = false, explicit_family = false, explicit_size = false, explicit_underline = false, explicit_strike = false;
  bool explicit_number_format = false, explicit_wrap = false;
  CellEdges edges;
  std::string font_name;
  double font_points = 0;
  int font_size = 0;
  bool underline = false, strike = false;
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
  bool VisitChoices(const OfficeDocument& document, CellAddress target, base::FunctionRef<bool(const std::u16string&)> visit) const;
  bool Accepts(std::u16string_view text, const OfficeDocument& document, CellAddress target, std::optional<double> date, double lower, double upper) const;
};

struct ConditionalCellRule {
  std::string expression;
  int priority;
  bool stop;
  std::optional<size_t> style;
  size_t range_group;
  std::string comparison;
  std::string first, second;
  void SetMatchText(std::u16string text);
  std::optional<std::u16string> match_text;
  std::shared_ptr<const re2::RE2> search_pattern;
  std::optional<bool> contains_errors, contains_blanks;
  enum class Statistic { kNone, kTop, kBottom, kAbove, kBelow };
  Statistic statistic = Statistic::kNone;
  int rank = 0, deviations = 0;
  bool percent = false, include_equal = false;
  struct ColorStop {
    enum Type { kMin, kMax, kNumber, kPercent, kPercentile, kFormula };
    Type type;
    double value;
    uint32_t rgb;
    std::optional<SheetCommand> formula;
    bool inclusive = true;
  };
  std::optional<CellIcon::Family> icons;
  bool reverse_icons = false;
  std::vector<ColorStop> scale;
  bool data_bar = false, show_value = true;
  int min_length = 10, max_length = 90;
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
  struct Formula { std::string expression; bool array; };
  std::map<int, Formula> calculated_columns;
};

// Criteria saved with a worksheet or table AutoFilter.
struct AutoFilterColumn {
  int column;
  enum Kind { kValues, kCustom, kCalendarMonths, kDynamicInterval, kAboveAverage, kBelowAverage, kUnknown } kind = kUnknown;
  std::set<std::u16string> values;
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
              kHeader, kTotal, kFirstHeader, kLastHeader, kFirstTotal, kLastTotal, kAreaCount };
  struct Element {
    DifferentialStyle style;
    std::array<CellBorder, 6> edges;  // Outer sides, then internal horizontal and vertical edges.
    int size = 1;
  };
  CellRange range;
  bool header, total, rows, columns, first, last;
  std::array<Element, kAreaCount> elements;
  // -1 designates a table-wide override, other keys are worksheet columns.
  enum Region { kDataRegion, kHeaderRegion, kTotalRegion };
  std::map<std::pair<int, Region>, Element> overrides;
};

struct SheetDrawing {
  struct Marker { CellAddress cell; gfx::Vector2d offset; };
  Marker from, to;
  gfx::Point absolute;
  gfx::Size extent;
  bool two_cell = false, fixed_origin = false, fixed_size = false, rounded = false;
  int original_top = 0, original_bottom = 0;
  bool wrap_text = true, overflow_text = true;
  InlinePicture picture;
  std::vector<Run> runs;
  gfx::Insets insets;
  std::string alignment, vertical, external;
  std::optional<std::pair<size_t, CellAddress>> destination;
  std::optional<uint32_t> fill, stroke;
  float stroke_width = 1;
  gfx::Size bevel;
};

struct WorksheetStyles {
  bool chart_sheet = false;
  std::vector<SheetDrawing> drawings;
  struct Note {
    WordComment comment;
    bool visible = false;
    std::optional<std::array<int, 8>> anchor;
  };
  struct SortKey {
    int index, priority;
    bool descending;
  };
  struct Filter {
    CellRange range;
    std::string part;
    std::set<int> hidden_buttons;
    std::map<int, AutoFilterColumn> criteria;
    std::vector<SortKey> sort_keys;
  };
  std::vector<Filter> filters;
  std::vector<SortKey> sorted_columns, sorted_rows;
  bool HasFilterButton(CellAddress cell) const {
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
  struct PivotTable { std::string part; CellRange result; };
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
  std::vector<std::vector<CellRange>> conditional_ranges;
  std::optional<double> default_column_width;
  int base_column_width = 8;
  std::map<int, int> best_fit_ranges;
  std::map<int, double> auto_widths;
  bool IsBestFit(int column) const {
    auto it = best_fit_ranges.lower_bound(column);
    return it != best_fit_ranges.end() && it->second <= column && !resized_columns.contains(column);
  }
  std::map<int, std::pair<int, double>> column_widths;
  SheetRowGeometry row_geometry;
  std::map<int, double> resized_rows, resized_columns;
  bool format_cells_allowed = true;
  bool format_rows_allowed = true, format_columns_allowed = true;
  CellAddress last_cell;
  struct SharedFormula { CellAddress master; CellRange range; std::string expression; };
  std::map<unsigned, SharedFormula> shared_formulas;
  CellAddress active_cell{1, 0};
  std::vector<CellRange> selected_ranges;
  bool selection_changed = false;
  std::optional<CellAddress> saved_single_selection;
  int frozen_columns = 0, frozen_rows = 0;
  std::optional<CellAddress> pane_origin;
  std::vector<CellValidation> validations;
  const CellValidation* Validation(CellAddress cell) const;
  bool right_to_left = false;
  struct PrintPage {
    std::vector<CellRange> areas;
    gfx::Size paper{816, 1056};
    gfx::Insets margins = gfx::Insets::VH(72, 67);
    int scale = 100, fit_width = 1, fit_height = 1;
    bool fit = false;
    struct Titles { std::pair<int, int> rows{}, columns{}; } titles;
    struct HeadFoot { std::u16string header, footer; };
    std::array<HeadFoot, 3> head_foot;  // odd/default, even, first
    int header_margin = 29, footer_margin = 29, first_number = 1;
    bool different_first = false, different_even = false, over_then_down = false;
    bool align_margins = true, scale_header = true, gridlines = false;
    std::set<int> row_breaks, column_breaks;
  };
  PrintPage print_page;
  enum class View { kNormal, kPageLayout, kPageBreakPreview } view = View::kNormal;
  bool show_gridlines = true;
  bool DrawGridlines() const { return view == View::kPageLayout ? print_page.gridlines : show_gridlines; }
  bool show_headings = true;
  bool show_formulas = false;
  bool show_zeros = true;
  bool recalc_on_load = false;
  bool protected_contents = false;
  bool select_locked = true, select_unlocked = true;
  std::map<int, size_t> rows;
  // Nonoverlapping column ranges keyed by their last column (zero based).
  std::map<int, std::pair<int, size_t>> columns;
  std::set<int> filtered_rows, uncertain_filter_rows;
  // Rows excluded by just one filter can be offered again in that column's menu.
  std::map<int, std::pair<size_t, int>> sole_filter;
  bool RowHidden(int row) const { return row_geometry.Hidden(row); }
  std::map<int, int> hidden_columns;  // Last column to first column, zero based.
  std::vector<CellRange> array_results;
  std::vector<CellRange> merges;
  CellAddress Anchor(CellAddress address) const;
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
                                              PreviewCallback preview = {});
  static std::unique_ptr<OfficeDocument> Preview(std::shared_ptr<const PackageData> snapshot,
                                                 OpeningViewport viewport);
  std::optional<OpeningViewport> opening_viewport;
  static SaveResult Write(std::shared_ptr<const PackageData> snapshot, base::FilePath source,
                          base::FilePath destination,
                          std::string expected_digest, DocumentEdits changes, WordFieldValues fields);
  void Edit(Cursor before, gfx::Range after, std::u16string_view text, const CharacterFormat* typing = nullptr);
  Cursor Split(Cursor cursor, std::u16string_view pasted = {}, const CharacterFormat* typing = nullptr);
  bool CanInsertTable(size_t block, int rows, int columns) const;
  std::vector<Block> TableCells(const Block& anchor, size_t block_count, int rows, int columns, uint64_t id) const;
  Cursor InsertTable(Cursor cursor, int rows, int columns);
  Cursor Join(Cursor cursor, size_t right);
  bool StructuralHistory(bool redo) const;
  gfx::Range ReplaceText(Cursor cursor, base::span<const gfx::Range> matches,
                         std::u16string_view replacement, const CharacterFormat* typing);
  // Ranges refer to the source paragraph, in UTF-16 units. Apply from one
  // snapshot so replacement text is never matched again in the same edit.
  static void RewriteRanges(Block& block, base::span<const gfx::Range> matches,
                            std::u16string_view replacement, const CharacterFormat* format);
  Block EmptyStoryParagraph() const;
  void CommitStory(const std::string& part, const std::optional<StorySetup>& setup,
                   std::vector<Block> changed);
  std::string StoryHistory(bool redo) const;
  size_t BookmarkBlock(const Bookmark& bookmark) const;
  void NumberParagraphs();
  void RefreshCaptionFields();
  std::optional<std::u16string> StyleReference(const Run& run, size_t first, size_t end) const;
  std::map<std::string, std::vector<size_t>> referenced_paragraphs;
  void NumberSlideParagraphs();
  void ApplyFormat(Cursor cursor, const CharacterFormat& format);
  // Ranges are sorted, non-overlapping UTF-16 offsets in the same block.
  void ApplyFormat(Cursor cursor, const CharacterFormat& format, base::span<const gfx::Range> ranges);
  static void ApplyParagraphPatch(Block& updated, const ParagraphPatch& patch);
  void FormatParagraph(Cursor cursor, const ParagraphPatch& patch);
  bool CanSetPage(size_t section, const PageSetup& setup) const;
  void SetPage(size_t section, const PageSetup& setup);
  bool PageHistory(bool redo) const;
  bool CommitScriptEdits(Cursor before, Cursor after, std::map<size_t, Block> paragraphs, ScriptWordEdits edits);
  std::unique_ptr<OfficeDocument> SheetScriptSnapshot() const;
  bool SetScriptCell(size_t sheet, CellAddress address, std::u16string text, CellInputType type, bool& changed);
  void CommitScriptCells(ScriptCells cells);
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
  DocumentEdits Changes() const;
  std::optional<double> Summarize(size_t section, const SheetCommand& command) const;
  bool CanWriteFormula(size_t section, const SheetCommand& command) const;
  std::optional<size_t> WriteFormula(size_t section, const SheetCommand& command);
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
  Block ExpandScalar(size_t sheet, CellAddress address, const WorksheetStyles::Scalar& scalar) const;
  std::u16string FilterValue(const Block& cell) const;
  void ClassifyFilterRows(size_t sheet, CellRange range, base::span<const int> hidden_rows,
                          const AutoFilterColumn& filter, std::optional<size_t> filter_index = {});
  bool VisitSheetCells(size_t sheet, CellRange range, base::FunctionRef<bool(const Block&)> visit,
                       size_t* formula_visits = nullptr) const;
  std::optional<size_t> OpenBlankCell(size_t sheet, CellAddress address, bool for_selection = false);
  bool CanSelectCell(size_t sheet, CellAddress address) const;
  std::optional<CellAddress> NextProtectedCell(size_t sheet, CellAddress from, bool horizontal, bool backwards) const;
  bool CanEditCell(size_t sheet, size_t style) const;
  bool CanAddWorksheet() const { return format == "xlsx" && !opening_viewport && !workbook_structure_locked; }
  bool AddWorksheet();
  bool WorksheetHistory(bool redo) const;
  bool workbook_structure_locked = false;
  std::set<std::u16string> other_tab_names;
  bool CanResizeTrack(SheetTrack track) const;
  bool ResizeTrack(SheetTrack track, double size);
  bool date1904 = false, unicode_length = false;
  bool CurrentFormulaCache(const Block& cell) const;
  std::optional<SheetCommand> EnteredFormula(const Block& cell) const;
  bool calculation_complete = true;
  bool full_precision = true;
  double DisplayPrecision(size_t style, double value) const;
  bool manual_calculation = false;
  bool calculate_on_save = true;
  std::vector<WordCheckbox> checkboxes;
  bool filling_forms = false, can_change_forms_protection = false;
  bool SetCheckbox(size_t id, WordCheckboxValue value);
  std::optional<size_t> CheckboxHistory(bool redo) const;
  static std::unique_ptr<OfficeDocument> ApplyPackageAction(std::shared_ptr<const PackageData> data,
      DocumentEdits changes, DocumentEdits action);
  bool can_review_insertions = false, can_review_deletions = false, can_review_paragraph_formatting = false;
  bool can_review_run_formatting = false;
  bool can_update_contents = false, updated_contents = false;
  void RecalculateWorkbook();
  OfficeChart ResolveSheetChart(const OfficeChart& source) const;
  std::string_view CellFormatCode(size_t style) const;
  static std::optional<std::u16string> FormatChartTick(double value, std::string_view code, bool date1904);
  Calculation CalculatedValue(const Block& cell) const;
  Calculation ScalarValue(const Block& cell, const Calculation& calculated) const;
  DifferentialStyle ConditionalStyle(const Block& cell, const Calculation& calculated = {}) const;
  std::vector<DifferentialStyle> differential_styles;
  std::string normal_font = "Calibri";
  double normal_font_points = 11;
  std::map<int, std::string> number_formats;
  std::vector<CellStyle> cell_styles;
  bool CanFormatSheetCell(size_t section) const;
  void SetCellNumberFormat(Cursor cursor, int format_id);
  void SetCellFormat(Cursor cursor, CellFormatCommand command, const CharacterFormat& font = {});
  bool can_save_workbook_view = false;
  std::optional<size_t> opening_tab_slot;
  std::optional<size_t> opening_sheet;
  std::vector<size_t> visible_sheets;
  std::map<std::u16string, size_t> sheet_by_name;
  const SheetTable* TableToExtend(size_t sheet, CellAddress selection) const;
  std::map<std::u16string, SheetTable> sheet_tables;
  std::map<std::pair<size_t, std::u16string>, std::optional<SheetCommand::RangeArgument>> defined_ranges;
  std::optional<SheetCommand::RangeArgument> TableRange(std::string_view expression) const;
  std::optional<SheetCommand::RangeArgument> DefinedRange(size_t sheet, std::string_view name) const;
  std::vector<WorksheetStyles> worksheet_styles;
  std::vector<bool> sheet_locked;
  std::vector<std::vector<CellRange>> reserved_cells;

  std::shared_ptr<const PackageData> snapshot;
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
  // Only locally editable preset shapes are registered. Empty means the original fill.
  std::map<int, std::optional<uint32_t>> shape_fills;
  // Offsets from the source DrawingML transform for independently movable shapes.
  std::map<int, gfx::Vector2d> shape_offsets;
  std::map<int, int> shape_parent_group;
  std::map<int, int> group_first_shape;
  struct SlideConnection {
    int start_shape, end_shape;
    gfx::PointF start, end;
    unsigned start_site, end_site;
  };
  std::map<int, gfx::Size> fitted_slide_sizes;
  using SiteResolver = std::function<std::optional<gfx::PointF>(unsigned, gfx::Size)>;
  std::map<int, SiteResolver> slide_sites;
  struct ResizeBasis { gfx::Vector2dF x, y; };
  std::map<int, ResizeBasis> slide_resize_bases;
  gfx::Vector2dF SlideResizeShift(const Block& block, gfx::Size fitted) const;
  gfx::PointF SlideEndpoint(const SlideConnection& connection, bool start) const;
  std::map<int, SlideConnection> slide_connections;
  gfx::Vector2d SlideOffset(int shape, const std::map<int, gfx::Vector2d>& offsets) const;
  bool MovesWith(int member, int owner) const;
  void SetShapeOffset(int shape, gfx::Vector2d offset);
  void SetShapeFill(int shape, uint32_t rgb);
  struct SlideViewSettings {
    double scale = 1;
    bool fit = false, snap_grid = true, snap_objects = false;
    std::optional<gfx::Point> origin;
    gfx::SizeF grid{8, 8};
    struct Guide { bool horizontal; int position; };
    std::vector<Guide> visible_guides;
  } slide_view;
  std::vector<gfx::Transform> slide_transforms;
  struct SlideEffect {
    int fade_ms = 0, travel_ms = 0, start_ms = 0;
    // -1 starts before the slide, +1 beyond the far edge.
    int x_edge = 0, y_edge = 0;
  };
  static constexpr int kWholeShape = -1;
  static constexpr int kShapeBackground = -2;
  struct SlideEntrance { int shape, first_paragraph, last_paragraph, step; SlideEffect effect; };
  struct SlideBuild {
    std::vector<SlideEntrance> entrances;
    int steps = 0;
  };
  std::map<size_t, SlideBuild> slide_builds;
  struct SlideFade { int duration_ms = 0; bool through_black = false; };
  std::set<size_t> slides_without_click_advance;
  std::map<size_t, SlideFade> slide_fades;
  std::optional<std::vector<size_t>> slide_show_order;
  bool show_animations = true, use_slide_timings = true, loop_slides = false;
  std::map<size_t, uint32_t> slide_advance_ms;
  std::map<size_t, std::u16string> speaker_notes;
  std::set<size_t> hidden_slides;
  std::map<std::string, size_t> slide_by_part;
  struct CommentRange { std::optional<Bookmark> start, end; };
  std::map<std::string, CommentRange> comment_ranges;
  std::map<std::string, Bookmark> bookmarks, bookmark_ends;
  std::optional<std::u16string> BookmarkText(const std::string& name) const;
  std::string word_zoom_mode;
  bool hide_word_page_space = false;
  bool shade_word_forms = true;
  std::optional<int> word_zoom_percent;
  int paper_width = 816;
  int paper_height = 1056;
  std::map<std::string, ParagraphFormat> paragraph_styles;
  std::map<std::string, std::string> paragraph_style_names;
  std::map<std::pair<int, int>, ListLevel> list_levels;
  ParagraphFormat default_word_paragraph;
  bool even_headers = false;
  bool original_even_headers = false;
  bool track_revisions = false;
  bool track_formatting = true;
  bool reliable_page_fields = true;
  std::vector<WordSection> word_sections;
  std::map<std::string, std::vector<Block>> word_stories;
  std::vector<Block> footnote_paragraphs;
  // Ordinary and continuation separator stories, indexed into footnote_paragraphs.
  std::array<std::pair<size_t, size_t>, 2> footnote_separators{};
  std::pair<size_t, size_t> footnote_continuation_notice{};
  std::map<int, std::pair<size_t, size_t>> footnote_ranges;

 private:
  struct ScriptParagraph {
    std::vector<Run> runs;
    ParagraphFormat format;
    ParagraphPatch patch;
    std::vector<WordPositionTab> tabs;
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
    std::map<SheetTrack, double> previous_auto_widths;
    std::optional<SheetTrack> resized_track;
    std::optional<size_t> previous_cell_style;
    std::optional<std::pair<int, gfx::Vector2d>> shape_offset;
    std::optional<std::pair<int, std::optional<uint32_t>>> shape_fill;
    std::optional<std::pair<size_t, WordCheckboxValue>> checkbox;
    std::u16string added_worksheet;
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
  void GrowBestFitColumn(const Block& cell, Change& change);
  void SwapShapeOffset(Change& change);
  void SwapAutoWidths(Change& change);
  void SwapTrackSize(Change& change);
  std::map<CellStyleEdit, size_t> derived_cell_styles_;
  void AppendWorksheet(const std::u16string& name);
  size_t added_worksheets_ = 0;
  uint64_t CellValueRevision() const {
    return script_revision_.value_or(position_ ? history_[position_ - 1].cell_value_revision : 0);
  }
  void Record(Change change);
  void RefreshStoredFormulaCaches(ParagraphEdits& edits) const;
  void RecalculateVolatileDatesOnOpen();
  struct HeldCalculation {
    FormulaResult result;
    uint64_t revision;
  };
  std::map<std::pair<size_t, std::string>, HeldCalculation> held_calculations_;
  uint64_t calculation_generation_ = 0, saved_calculation_generation_ = 0;
  const FormulaResult* HeldResult(const Block& cell, const SheetCommand& command) const;
  std::optional<SheetCommand> CellCommand(const Block& cell) const;
  Calculation OriginalResult(const Block& cell) const;
  std::optional<SheetCommand> ParseSheetFormula(std::u16string_view text, size_t sheet, CellAddress target) const;
  struct FormulaResults {
    std::map<std::pair<size_t, CellAddress>, Calculation> cells;
    struct LookupColumn {
      std::map<SheetOperand, int> first_row;
      int last_scanned = 0;
      bool scanning = false;
    };
    std::map<std::tuple<size_t, CellAddress, int>, LookupColumn> lookups;
    std::optional<double> today;
  };
  Calculation Evaluate(size_t section, const SheetCommand& command) const;
  struct PendingCell { size_t sheet; CellAddress address; std::optional<SheetOperand> value; std::optional<std::string> error; };
  Calculation EvaluateSheetFormula(size_t section, const SheetCommand& command,
      FormulaResults& results, size_t& visits, bool force, const PendingCell* pending = nullptr) const;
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
