#ifndef CROFFICE_ENGINE_MODEL_H_
#define CROFFICE_ENGINE_MODEL_H_

#include <set>

#include "crOffice/engine/package.h"

namespace croffice::ooxml {
inline constexpr Ns W = Ns::kWord;
inline constexpr Ns S = Ns::kSheet;
inline constexpr Ns P = Ns::kPresentation;
inline constexpr Ns A = Ns::kDrawing;

void ReadLineDash(Node* line, DrawingLinePattern& pattern);

struct Binding {
  std::string part;
  raw_ptr<Node> container = nullptr;
  std::vector<Node*> leaves;
  raw_ptr<Node> rich = nullptr;
  std::vector<Node*> joined_paragraphs;
  raw_ptr<Node> slide_transform = nullptr;
};

std::u16string DecodeSheetString(std::string_view value);
std::string EncodeSheetString(std::u16string_view value);

class Model {
 public:
  Model(Package& package, OfficeDocument& doc);
  ~Model();
  bool Add(Block block, Binding binding);
  bool Word(Node* root, DocumentEdits& edits);
  std::map<Node*, Node*> story_section_fields;
  std::map<std::string, std::string> open_bookmarks;
  std::map<std::string, std::shared_ptr<const WordCommentThread>> comment_threads;
  struct ContentsField {
    raw_ptr<Node> separate, end;
    std::string instruction;
  };
  std::vector<std::unique_ptr<Node>> removed_toc_nodes;
  // Keep projected SmartArt shapes alive for the existing paragraph bindings.
  std::vector<std::unique_ptr<Node>> diagram_shapes;
  size_t diagram_nodes = 0;
  std::vector<ContentsField> contents;
  struct FormBinding {
    raw_ptr<Node> properties;
    std::vector<Node*> text;
    raw_ptr<Node> end = nullptr;
    bool missing_separator = false;
  };
  std::vector<FormBinding> form_bindings;
  bool bind_form_fields = false;
  bool page_story = false;
  size_t word_section = 0;
  bool has_footnotes = false;
  std::set<Node*> section_ends;
  std::set<std::pair<bool, std::string>> move_ranges;
  std::set<int> revision_ids;
  int next_revision_id = 0;
  void StampRevision(Node* change);
  bool WriteWordField(Node* leaf, const Run& run, const std::u16string& value);
  bool Workbook(Node* root);
  bool AppendWorksheets(Node* root, size_t count);
  bool saving = false;
  std::map<std::pair<size_t, CellAddress>, Binding> addressed_edits;
  bool discard_row_bindings = false;
  bool AccountText(size_t units);
  void AddValidationInputs();
  bool Slides(Node* root);
  std::shared_ptr<const OfficeDocument> ReadWordDiagram(Node* ids, Node* theme, gfx::Size size);
  bool WriteShapeOffset(int shape, gfx::Vector2d delta);
  bool WriteShapeFill(int shape, uint32_t rgb);
  struct SlidePlacementBinding { Binding properties; gfx::Transform parent; };
  std::map<int, SlidePlacementBinding> move_bindings;
  bool WriteSlideConnections(const std::map<int, gfx::Vector2d>& offsets);
  std::map<int, Binding> fill_bindings;
  bool ReadPivotTables(const std::string& path, WorksheetStyles& styles);
  bool RefreshPivotTables(Node* workbook);
  struct PivotTrack { int original; std::optional<SheetOperand> label; std::string error; };
  bool ResizePivot(size_t sheet, CellRange old, CellRange result, int data_row, int data_column,
                   const std::vector<PivotTrack>& rows, const std::vector<PivotTrack>& columns);
  bool WritePivotValue(size_t sheet, CellAddress address, std::optional<double> value, const std::string& error);
  bool FinishWorkbook();
  struct ChartSource { std::string part; raw_ptr<Node> reference; SheetCommand::RangeArgument range; };
  std::map<Node*, ChartSource> chart_sources;
  bool WriteChartCaches(const DocumentEdits& edits);
  bool ExtendTable(size_t sheet, CellAddress selection);
  bool WriteValueFilter(const SheetValueFilter& filter);
  bool WriteCellFormats(const DocumentEdits& edits);
  bool WriteWorkbookTabs(Node* root, DocumentEdits::WorkbookTabs tabs);
  bool WriteSheetSelection(size_t sheet, CellAddress address);
  bool WriteTrackSize(SheetTrack track, double size, bool automatic);
  std::map<std::pair<std::string, CellAddress>, bool> formula_changes;
  bool UpdateCalculationChain();
  bool UpdateFormula(const SheetFormula& formula);
  void UpdateFormulaCache(Node* cell, const Calculation& result);
  std::vector<std::string> worksheets;
  std::vector<std::string> sheet_ids;
  bool UpdateWord(Binding& binding, const Block& block, const BlockEdit& edit);
  bool UpdateCell(Binding& binding, const Block& block, const std::vector<Run>& runs);
  bool ResizeSlideShape(Binding& binding, const Block& block, gfx::Size size);
  void UpdateSlide(Binding& binding, const Block& block, const BlockEdit& edit);

  const raw_ref<Package> package;
  const raw_ref<OfficeDocument> doc;
  Relationships links;
  std::vector<Binding> bindings;
  std::set<std::string> modified;
  std::string strings_part;
  std::vector<Node*> shared_strings;
 private:
  size_t text_units_ = 0;
  size_t run_count_ = 0;
};

bool ResolveSheetQualifier(std::string_view& ref, const OfficeDocument& doc, size_t& sheet);
std::shared_ptr<OfficeChart> ReadChart(Model& model, const Relationships& links, Node* reference,
                                      base::FunctionRef<std::optional<uint32_t>(Node*, size_t)> color, std::optional<size_t> sheet = {});

std::string ThemeTypeface(Node* group, std::string_view slot, const std::string& language,
                          const std::string& alternate = {});
std::string ExternalOfficeLink(const std::string& address, const std::string& anchor = {});
bool IsAlternate(const Node& node);
bool SupportsWordShapeChoice(Node& choice);
Node* SelectBranch(Node& alternate);
Node* First(Node* node, Ns ns, std::string_view local);
std::optional<TextOverflow> ReadTextOverflow(Node* body);
std::string Attr(Node* node, std::string_view key, Ns ns = Ns::kOther);
std::string Value(Node* node);
uint32_t ApplyDrawingColorTransforms(Node* source, uint32_t color);
double DrawingPercent(std::string_view value, double fallback, double low, double high);
gfx::RectF PictureSource(Node* fill);
int Units(std::string_view value, double per_pixel, int fallback, int low, int high);
const Relationship* Related(const Relationships& links, std::string_view role);
bool ContentType(const Package& package, const std::string& path, std::string_view suffix);
}  // namespace croffice::ooxml
#endif
