#ifndef CROFFICE_WORD_LAYOUT_H_
#define CROFFICE_WORD_LAYOUT_H_

#include <algorithm>
#include <map>
#include <set>
#include <string_view>
#include <tuple>
#include <vector>

#include "base/containers/span.h"
#include "base/functional/callback.h"
#include "base/time/time.h"
#include "crOffice/office_document.h"
#include "libcr/document_text_layout.h"
#include "ui/gfx/font_list.h"
#include "ui/gfx/geometry/insets.h"
#include "ui/gfx/render_text.h"

struct _PangoLayout;
struct _PangoLayoutLine;

namespace croffice {

struct WordPiece {
  size_t block;
  gfx::Rect bounds;
  int source_y;
  int source_height;
  size_t first_character;
  bool repeated = false;
  size_t text_start = 0;
  size_t text_end = SIZE_MAX;
  size_t visible_text_end = SIZE_MAX;
  bool endnote_divider = false;
  bool beneath_text = false;
  bool ellipsis = false;
  std::optional<size_t> textbox_frame;
  std::shared_ptr<const gfx::Transform> textbox_orientation;
  std::optional<gfx::Rect> cell_bounds;
  std::optional<gfx::Size> drop_cap_source;
  bool vertical_section = false;
  bool operator==(const WordPiece&) const = default;
};

struct WordPageNumber {
  int64_t value = 1;
  std::u16string label;
  size_t section_pages = 0;
  size_t section_number = 1;
  size_t physical_page = SIZE_MAX;
  std::optional<bool> header;
  std::u16string chapter_prefix;
  bool operator==(const WordPageNumber&) const = default;
};

struct WordBookmarkReference {
  WordPageNumber page;
  std::pair<size_t, size_t> position;
  std::optional<std::pair<size_t, size_t>> end_position;
  std::optional<std::u16string> text, note_mark;
  std::shared_ptr<const WordListNumber> number;
  bool operator==(const WordBookmarkReference&) const = default;
};

struct WordCellFill {
  WordShading shading;
  int table;
  uint64_t inserted_table;
  bool operator==(const WordCellFill&) const = default;
};
using WordCellFills = std::vector<std::pair<gfx::Rect, WordCellFill>>;

struct WordBorder {
  CellBorder edge;
  int table;
  uint64_t inserted_table;
  bool operator==(const WordBorder&) const = default;
};
using WordBorderLines = std::vector<std::pair<gfx::Rect, WordBorder>>;

struct BlockPage {
  size_t section;
  size_t first;
  size_t end;
  int top = 0;
  int height = 0;
  std::vector<WordPiece> pieces;
  std::map<size_t, int> textbox_height_changes;
  WordBorderLines cell_borders;
  WordCellFills cell_fills;
  std::vector<WordPiece> footnotes;
  std::vector<int> note_references;
  struct Picture {
    size_t block, index;
    gfx::Rect bounds;
    bool operator==(const Picture&) const = default;
  };
  std::vector<Picture> pictures;
  bool has_nonoverlapping_picture = false;
  std::vector<gfx::Rect> floating_table_exclusions;
  struct PlacedTable {
    gfx::Rect bounds;
    bool allow_overlap;
    size_t end_block;
    bool operator==(const PlacedTable&) const = default;
  };
  bool has_nonoverlapping_table = false;
  std::vector<PlacedTable> placed_tables;
  std::vector<gfx::Rect> frame_exclusions;  // Column coordinates, relative to the body top.
  int footnote_height = 0;
  int beneath_note_height = 0;
  int body_extent = 0;
  int repeated_height = 0;
  WordPageNumber number;
  bool first_in_section = false;
  int header_height = 0, footer_height = 0;
  int body_top = 0, body_bottom = 0;  // Distances from the respective page edges.
  struct LineNumber {
    size_t piece;
    int top, right;
    int64_t number;
    bool operator==(const LineNumber&) const = default;
  };
  std::vector<LineNumber> line_numbers;
  // Viewport crop in physical page coordinates, set after pagination is complete.
  int display_inset = 0, display_height = 0;
  int BodyHeight() const { return std::max(1, height - body_top - body_bottom); }
  bool operator==(const BlockPage&) const = default;
};

inline constexpr int kPageGap = 16;

struct WordLine {
  int bottom;
  size_t start;
  bool page_break_after;
  bool column_break_after = false;
  Run::Clear clear = Run::Clear::kNone;
};

// Shared by field painting and pagination so the right-aligned tab reserves
// exactly the same space for its number when a long TOC entry wraps.
class WordFieldLayout {
 public:
  WordFieldLayout(const Block& block, std::vector<Run> runs);
  ~WordFieldLayout();
  int Layout(gfx::Rect area);
  gfx::Size MeasureSpan(int available, bool natural_width);
  gfx::RenderText* left() const { return left_.get(); }
  gfx::RenderText* right() const { return right_.get(); }
 private:
  int tab_;
  bool fit_cell_;
  float grid_pitch_;
  std::unique_ptr<gfx::RenderText> left_, right_;
  std::unique_ptr<Block> leading_left_, leading_right_;
};

using TabLeaders = std::map<size_t, ParagraphFormat::TabStop::Leader>;
gfx::Size LayoutWordMatrix(const WordMatrix& matrix, gfx::Canvas* canvas = nullptr, gfx::Size bounds = {}, int* baseline = nullptr,
                           std::vector<int>* row_bottoms = nullptr, int layout_width = 0);
void PaintCharacterBorder(gfx::Canvas& canvas, gfx::Rect box, const ParagraphBorder& border);
void DrawUnderlinePattern(gfx::Canvas& canvas, gfx::Rect box, Run::LinePattern style, bool heavy, SkColor color,
                          const cc::PaintFlags* brush = nullptr);
void DrawWordTabLeader(gfx::Canvas& canvas, ParagraphFormat::TabStop::Leader leader,
                       int left, int right, int baseline, int font_size, SkColor color);
struct WordMetrics;

void PaintDrawingGradient(gfx::Canvas& canvas, const gfx::Rect& bounds, const SlideGradient& gradient);

// Shapes text and inline objects in one paragraph. Pagination and painting
// share the same line baselines and logical character offsets.
class WordInlineLayout {
 public:
  WordInlineLayout(const Block& block, gfx::Insets insets, int width, int max_image_height,
                   int first_indent, WordMetrics& metrics);
  ~WordInlineLayout();
  gfx::Range RunBytes(size_t first, size_t end) const;
  std::vector<gfx::Rect> RangeBounds(gfx::Range bytes) const;
  size_t CaretAt(gfx::Point point) const;
  int LinkAt(gfx::Point point) const;
  std::u16string SelectedText(gfx::Range bytes) const;
  size_t length() const { return length_; }
  void Paint(gfx::Canvas* canvas, gfx::Rect clip, gfx::Range selection, SkColor selection_color) const;
 private:
  std::vector<std::pair<size_t, size_t>> run_positions_;
  std::shared_ptr<_PangoLayout> layout_;
  struct Line { int top; int bottom; int x; int baseline; raw_ptr<_PangoLayoutLine> shaped; };
  std::vector<Line> lines_;
  struct Link { size_t begin; size_t end; int target; };
  std::vector<Link> links_;
  struct GradientSpan { int begin, end; std::shared_ptr<const SlideGradient> fill; std::optional<std::pair<uint32_t, float>> outline; std::shared_ptr<const WordTextOutline> outline_style; };
  std::vector<GradientSpan> gradients_;
  struct StrikeSpan { int begin, end, size; uint32_t rgb; };
  std::vector<StrikeSpan> double_strikes_;
  struct UnderlineSegment { gfx::Rect bounds; Run::LinePattern pattern; bool heavy; SkColor color; };
  std::vector<UnderlineSegment> underlines_;
  std::vector<std::pair<gfx::Rect, std::shared_ptr<const ParagraphBorder>>> character_borders_;
  struct EmphasisMark { gfx::Rect bounds; char16_t glyph; gfx::FontList font; SkColor color; };
  std::vector<EmphasisMark> emphasis_;
  std::vector<int> images_;
  std::vector<std::pair<size_t, size_t>> display_only_;
  std::map<size_t, std::string> object_text_;
  std::vector<size_t> tab_bytes_;
  // Source scalar for a displayed small capital, keyed by its shaped UTF-8 offset.
  std::vector<std::pair<size_t, int32_t>> small_cap_sources_;
  struct LeaderSpan { ParagraphFormat::TabStop::Leader leader; int left, right, baseline; };
  std::vector<LeaderSpan> leaders_;
  int font_size_ = 0;
  size_t length_ = 0;
  int left_inset_ = 0;
  SkColor foreground_ = SK_ColorBLACK;
};

struct WordMetrics {
  std::shared_ptr<WordInlineLayout> inline_layout;
  int width = 0;
  int overflow_left = 0, overflow_right = 0;
  int text_width = 0;
  gfx::Insets insets;
  std::vector<WordLine> lines;
  std::vector<gfx::Rect> picture_bounds;
  int math_layout_width = 0;
  std::map<size_t, std::u16string> field_values;
};

Block WordFragment(const Block& block, size_t begin, size_t end);
void MeasureInlineParagraph(const Block& block, gfx::Insets insets, int width, int page_height, WordMetrics& result);

// A row and the floating objects anchored to a paragraph finish together.
// Pages below complete_pages() can be displayed while the rest are measured.
class WordPagination {
 public:
  using StoryMeasure = base::RepeatingCallback<int(const BlockPage&, size_t, bool, std::vector<gfx::Rect>*)>;
  WordPagination(size_t block_count, StoryMeasure measure_story);
  ~WordPagination();
  bool Advance(const OfficeDocument& doc, std::vector<WordMetrics>& cache,
               base::TimeTicks deadline, size_t page_goal);
  size_t complete_pages() const { return complete_pages_; }
  std::vector<BlockPage> pages;
 private:
  struct Flow {
    size_t page = 0;
    int y = 0;
    auto operator<=>(const Flow&) const = default;
  };
  struct LaidOutCell {
    size_t block;
    int x;
    int width;
    Flow start;
    Flow content_end;
    size_t first_piece;
    size_t piece_count;
    size_t end;
    bool clipped = false;
  };
  // A merged box is ready once the last participating row has a height.
  std::multimap<int, LaidOutCell> cells_;
  struct TextBoxSlice { size_t block, begin, end; int height; };
  std::map<size_t, std::vector<TextBoxSlice>> textbox_slices_;
  bool indexed_textboxes_ = false;
  void IndexTextBoxes(const OfficeDocument& doc);
  size_t next_block_ = 0;
  size_t section_ = 0;
  size_t page_ = 0;
  int used_height_ = 0;
  int column_ = 0;
  int column_top_ = 0;
  // Horizontal table bounds relative to its column, shared by all its rows.
  struct TableBand { int x, width; };
  std::optional<TableBand> wrapped_table_;
  struct FloatingTable {
    Flow anchor;
    size_t end;
    int left, width, shift, column, column_top;
    gfx::Insets distance;
    bool allow_overlap;
  };
  std::optional<FloatingTable> floating_table_;
  gfx::Range autofit_blocks_;
  std::pair<int, int> autofit_widths_{};
  std::vector<int> autofit_edges_;
  size_t numbered_page_ = SIZE_MAX, numbered_section_ = SIZE_MAX;
  int64_t line_number_ = 0;
  std::optional<std::pair<int, uint64_t>> numbered_table_;
  bool indexed_chapters_ = false;
  std::map<std::pair<size_t, int>, std::vector<size_t>> chapter_headings_;
  size_t complete_pages_ = 0;
  struct TableHeader {
    int table = -1;
    size_t page = 0;
    int top = 0;
    int height = 0;
    std::vector<WordPiece> pieces;
    std::vector<BlockPage::Picture> pictures;
    WordCellFills fills;
    WordBorderLines borders;
  };
  TableHeader header_;
  std::set<int> placed_notes_;
  size_t last_note_page_ = 0;
  std::map<std::pair<size_t, size_t>, int> endnote_pages_;  // Bottom of the divider in body coordinates.
  struct NoteDecorationLayout {
    int height = 0;
    std::vector<int> paragraphs;
  };
  std::map<std::tuple<int, int, std::pair<size_t, size_t>>, NoteDecorationLayout> note_decorations_;
  StoryMeasure measure_story_;
  std::vector<size_t> starts_;
  std::vector<int> keep_height_;
};

const std::vector<std::u16string>& InstalledWordFontFamilies();
int WordMirrorOffset(const Block& block, size_t page);
int WordGridTextWidth(int width, float pitch);
int WordSideIndent(const Block& block, bool right, const gfx::FontList* fallback = nullptr);
char16_t WordEmphasisGlyph(const Run& run);
bool WordCompressiblePunctuation(int32_t cp);
std::u16string_view WordHangingPunctuation(const Run& run);
std::vector<gfx::Range> WordRtlRanges(const Run& run, std::u16string_view text, int32_t before, int32_t after);
float WordUnderlineDescent(const Block& block, const Run& run, int32_t cp, int pixels);
const std::string& WordFontFamily(const Run& run, int32_t codepoint);
gfx::FontList FormFont(const WordFormChoices& choices, size_t selection);
gfx::Size InlineObjectSize(const InlinePicture& object, int* baseline = nullptr);
gfx::FontList BlockFont(const Block& block, const gfx::FontList* fallback = nullptr);
std::map<size_t, float> WordTabWidths(const Block& block, base::span<const Run> runs,
                                      const std::map<size_t, int>& image_widths = {}, TabLeaders* leaders = nullptr);
gfx::RenderText::CellSpacing WordCellSpacing(const Block& block, const Run& run, int32_t cp, int32_t next, int font_size,
                                            std::map<std::string_view, bool>& fixed_pitch);
std::pair<bool, bool> WordLineProhibitions(const Run& run, int32_t codepoint);
libcr::DocumentBreakOptions ParagraphBreakOptions(const Block& block, base::span<const Run> runs);
void FitWordCellText(gfx::RenderText& text, int width);
bool StyleRuns(gfx::RenderText* render, const Block& block, base::span<const Run> runs, TabLeaders* leaders = nullptr,
               const gfx::BreakList<double>* font_scales = nullptr);
gfx::Rect WordMarkerBounds(const Block& block);
int WordSpacingPixels(const Block& block, bool before, const gfx::FontList* fallback = nullptr);
gfx::Insets WordParagraphSpacing(base::span<const Block> blocks, size_t index);
gfx::Insets WordInsets(const OfficeDocument& doc, size_t index);
std::vector<BlockPage> PaginateWord(const OfficeDocument& doc, std::vector<WordMetrics>& cache,
                                    WordPagination::StoryMeasure measure_story);
std::u16string PageFieldText(const Run& run, const WordPageNumber& page, size_t count,
                             const std::map<std::string, WordBookmarkReference>& references, const WordListNumber* source = nullptr);

}  // namespace croffice
#endif
