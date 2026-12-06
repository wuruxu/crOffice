#ifndef CROFFICE_ENGINE_MODEL_H_
#define CROFFICE_ENGINE_MODEL_H_

#include <set>

#include "crOffice/engine/package.h"

namespace croffice::ooxml {
inline constexpr Ns W = Ns::kWord;
inline constexpr Ns S = Ns::kSheet;
inline constexpr Ns P = Ns::kPresentation;
inline constexpr Ns A = Ns::kDrawing;

Node* SupportedSlideTransition(Node* transition);
void Orient(gfx::Transform& matrix, Node* transform);
std::optional<gfx::RectF> Coordinates(Node* transform, std::string_view offset, std::string_view extent, bool line = false);
gfx::Transform GroupTransform(Node* transform, gfx::Transform parent);

void ReadPictureEffects(InlinePicture& picture, Node* blip,
                        base::FunctionRef<std::optional<uint32_t>(Node*)> resolve);
std::optional<DrawingShadow> ReadDrawingShadow(Node* node, std::optional<uint32_t> color);
std::map<std::string, std::string> ShapeStyle(Node* shape);
double ShapeUnit(std::string_view value, double fallback = 0);
std::vector<SlideGeometry::Path> CustomShapePaths(Node* geometry, gfx::SizeF size);
std::optional<SlideGeometry::Kind> PresetShape(std::string_view preset);
void ApplyPresetAdjustments(Node* preset, SlideGeometry& shape);
gfx::Vector2dF DrawingLightDirection(Node* properties);
std::optional<WordShading> DrawingPattern(std::string_view name, uint32_t foreground, uint32_t background);
float ReadSoftEdge(Node* effects);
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
  void RegisterNote(NoteKey key, const std::string& part, Node* content);
  bool WriteNote(NoteKey key, const std::u16string& value, const std::vector<std::u16string>& sections);
  Node* CreateSpeakerNote(size_t section, std::string& part);
  std::map<NoteKey, std::pair<std::string, Node*>> note_targets;
  std::map<std::u16string, SheetTableStyle::Element> named_sheet_styles;
  std::map<Node*, Node*> story_section_fields, ref_format_sources;
  std::map<std::string, std::string> open_bookmarks;
  std::map<std::string, std::shared_ptr<const WordCommentThread>> comment_threads;
  std::map<std::string, Bookmark> comment_references;
  struct ContentsField {
    raw_ptr<Node> separate, end;
    std::string instruction;
  };
  std::vector<std::unique_ptr<Node>> imported_word_content;
  std::map<Node*, InlinePicture> imported_word_pictures;
  struct ImportedImageParts { std::string bitmap, svg; };
  std::map<Node*, ImportedImageParts> imported_drawing_parts;
  std::map<Node*, std::string> imported_hyperlinks;
  size_t imported_word_bytes = 0, imported_word_nodes = 0;
  std::vector<std::unique_ptr<Node>> removed_word_nodes;
  // Keep projected SmartArt shapes alive for the existing paragraph bindings.
  std::vector<std::unique_ptr<Node>> diagram_shapes;
  std::map<Node*, int> diagram_font_floors;  // Hundredths of a point by layout-generated paragraph.
  std::map<Node*, std::pair<Binding, Binding>> diagram_paragraphs;
  std::map<size_t, Binding> diagram_data_bindings;
  size_t diagram_nodes = 0;
  std::vector<ContentsField> contents, indexes;
  std::vector<Node*> index_entry_fields;
  struct ContentsEntry {
    raw_ptr<Node> field;
    Bookmark position;
    std::string title, type;
    int level = 1;
    bool omit_page = false;
  };
  std::map<Node*, std::vector<ContentsEntry>> contents_entries;
  bool unsupported_index = false, has_locked_index = false;
  struct FormXmlTarget {
    raw_ptr<Node> element;
    std::string part, attribute, uri;
    std::string Value() const;
  };
  struct RichBinding {
    FormXmlTarget target;
    std::unique_ptr<XmlPart> payload;
    raw_ptr<Node> body;
    bool changed = false;
  };
  std::map<Node*, RichBinding> rich_controls;
  bool WriteRichBindings();
  std::optional<std::map<std::string, std::string>> custom_xml_parts;
  std::optional<std::map<std::string, std::u16string>> glossary_placeholders;
  std::set<Node*> bound_repeating_sections;
  std::set<size_t> stale_repeat_fields;
  using XmlChildNames = std::pair<std::string_view, std::string_view>;
  std::map<Node*, std::map<XmlChildNames, std::vector<Node*>>> indexed_xml_children;
  std::map<std::pair<Node*, std::string>, size_t> form_xml_groups;
  struct FormBinding {
    raw_ptr<Node> properties;
    std::vector<Node*> text;
    raw_ptr<Node> end = nullptr;
    bool missing_separator = false;
    std::optional<FormXmlTarget> mapped;
  };
  std::vector<std::unique_ptr<Node>> removed_form_controls;
  std::vector<FormBinding> form_bindings;
  bool bind_form_fields = false;
  bool permission_text_only = false;
  std::set<Node*> permission_text;
  std::map<Node*, std::map<std::string, Node*>> vml_templates;
  std::map<std::string, Node*> movable_word_drawings;
  bool page_story = false;
  size_t word_section = 0, word_table_serial = 0;
  bool has_footnotes = false;
  std::set<Node*> section_ends;
  std::set<std::pair<bool, std::string>> move_ranges;
  std::map<std::pair<WordRevision::Kind, std::string>, size_t> review_index;
  std::set<int> revision_ids;
  int next_revision_id = 0;
  void StampRevision(Node* change);
  bool WriteWordField(Node* leaf, const Run& run, const std::u16string& value);
  bool Workbook(Node* root);
  bool AppendWorksheets(Node* root, const std::vector<std::u16string>& names);
  bool saving = false;
  std::map<std::pair<size_t, CellAddress>, Binding> addressed_edits;
  bool discard_row_bindings = false;
  bool AccountText(size_t units);
  void AddValidationInputs();
  bool Slides(Node* root);
  bool WriteSheetAction(Node* root, const DocumentEdits::SheetAction& action);
  bool WriteSlideAction(Node* root, const DocumentEdits::SlideAction& action);
  std::shared_ptr<const OfficeDocument> ReadWordDiagram(Node* ids, Node* theme, gfx::Size size);
  bool WritePictureSize(int shape, gfx::Size size);
  bool AppendSlides(const SlideObjectEdits& edits);
  bool AddSlideConnectors(const std::vector<SlideObjectEdits::Connector>& connectors);
  bool WriteSlideObjects(const SlideObjectEdits& edits, std::map<std::string, std::string>& replacements);
  std::map<int, raw_ptr<Node>> inherited_shape_effects;
  bool WriteSlideTransform(const SlideTransformEdit& edit, gfx::Transform& delta);
  bool WriteShapeOffset(int shape, gfx::Vector2d delta);
  bool WriteShapeStyle(int shape, const SlideFillEdit* fill, const SlideOutlineEdit* outline);
  struct SlidePlacementBinding { Binding properties; gfx::Transform parent; };
  std::map<int, SlidePlacementBinding> move_bindings;
  bool WriteSlideConnections(const std::map<int, gfx::Vector2d>& offsets, const std::map<int, gfx::Transform>& transforms);
  std::map<int, Binding> slide_chart_bindings, stacking_bindings, slide_hyperlink_bindings;
  struct SlideChartUsage { bool shared = false; std::weak_ptr<OfficeChart> first; };
  std::map<std::string, SlideChartUsage> slide_chart_uses;
  std::map<int, Binding> fill_bindings, bend_bindings;
  std::map<int, Binding> diagram_fill_points;
  std::map<std::string, std::vector<int>> diagram_fill_parts;
  bool WriteConnectorBend(int shape, const SlideAdjustments& adjustment);
  bool ReadPivotTables(const std::string& path, WorksheetStyles& styles);
  bool RefreshPivotTables(Node* workbook, const DocumentEdits& edits);
  struct PivotTrack {
    int original;
    std::optional<SheetOperand> label;
    std::string error;
    int label_offset = 1;
    std::optional<int> group;
    std::optional<SheetOperand> parent_label;
    std::string parent_error;
    std::map<int, std::pair<SheetOperand, std::string>> axis_labels;
  };
  bool ResizePivot(size_t sheet, CellRange old, CellRange result, int data_row, int data_column,
                   const std::vector<PivotTrack>& rows, const std::vector<PivotTrack>& columns);
  bool FitPivotTracks(size_t sheet, CellRange range);
  bool WritePivotValue(size_t sheet, CellAddress address, std::optional<double> value, const std::string& error);
  bool FinishWorkbook(bool completed, bool sparse_cache);
  std::map<std::string, std::unique_ptr<OfficeDocument>> embedded_chart_workbooks;
  struct ChartSource { std::string part; raw_ptr<Node> reference; SheetCommand::RangeArgument range; };
  std::map<Node*, ChartSource> chart_sources;
  bool WriteChartCaches(const DocumentEdits& edits, bool all_sources = false, std::string_view only_part = {});
  bool WriteConditional(const DocumentEdits::ConditionalEdit& edit);
  bool WriteSheetHyperlink(const DocumentEdits::SheetHyperlinkEdit& edit);
  bool WriteValidation(const DocumentEdits::ValidationEdit& edit);
  bool WriteFreezePanes(const DocumentEdits::FreezePanes& edit);
  bool WriteWordBodyEdits(const std::vector<WordBodyEdit>& edits, std::map<std::string, std::string>& replacements);
  bool WriteSheetChart(const DocumentEdits::SheetChartEdit& edit, std::map<std::string, std::string>& replacements);
  bool SetTableAppearance(const DocumentEdits::TableAppearance& edit);
  bool CreateSheetTable(const DocumentEdits::NewSheetTable& edit);
  bool ExtendTable(size_t sheet, CellAddress selection, bool select_row);
  bool WriteValueFilter(const SheetValueFilter& filter);
  bool ReapplySort(size_t sheet, const WorksheetStyles::Filter& filter);
  bool EnsureStylesPart(std::string& path);
  bool WriteCellFormats(const DocumentEdits& edits);
  bool WriteWorkbookTabs(Node* root, DocumentEdits::WorkbookTabs tabs);
  bool WriteSheetNotes(const DocumentEdits::SheetNoteTexts& edits);
  bool WriteSheetSelection(size_t sheet, const DocumentEdits::SheetSelection& state);
  bool WriteTrackSize(SheetTrack track, double size, bool automatic);
  std::map<std::pair<std::string, CellAddress>, bool> formula_changes;
  bool UpdateCalculationChain();
  bool UpdateFormula(const SheetFormula& formula);
  bool WriteLookupArrays(const DocumentEdits& edits);
  std::set<std::string> dynamic_metadata;
  std::optional<std::string> EnsureDynamicMetadata();
  std::map<std::pair<size_t, unsigned>, std::vector<std::pair<CellAddress, Node*>>> shared_members;
  void DetachSharedFormulas(const ParagraphEdits& edits);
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
  std::map<std::string, Relationships> word_story_relationships;
  std::vector<Binding> bindings;
  std::set<std::string> modified;
  std::string strings_part;
  std::vector<Node*> shared_strings;
 private:
  size_t text_units_ = 0;
  size_t run_count_ = 0;
};

bool IsHierarchyCategoryDimension(Node* ref);
bool WriteCategoryLevels(Node* ref, const SheetCommand::RangeArgument& source, const OfficeDocument& workbook,
                         const std::map<CellAddress, std::u16string>& current, bool& changed,
                         const std::map<CellAddress, std::u16string>* prior = nullptr);
OfficeChart::Reference ChartSourceRange(std::string_view formula, const OfficeDocument& doc, size_t sheet, bool multilevel = false);
OfficeChart::Reference ChartSourceRange(Node* ref, const OfficeDocument& doc, size_t sheet);
bool ResolveCellLink(std::string_view ref, const OfficeDocument& doc, size_t section, WorksheetStyles::Hyperlink& link);
bool ResolveSheetQualifier(std::string_view& ref, const OfficeDocument& doc, size_t& sheet);
std::shared_ptr<OfficeChart> ReadChart(Model& model, const Relationships& links, Node* reference,
                                      base::FunctionRef<std::optional<uint32_t>(Node*, size_t)> color, Node* host_scheme,
                                      Node* host_map = nullptr, std::optional<size_t> sheet = {});

std::string ThemeTypeface(Node* group, std::string_view slot, const std::string& language,
                          const std::string& alternate = {});
void ResolveDrawingFonts(Node* scheme, const std::string& language, const std::string& alternate, Run& run);
std::string ExternalOfficeLink(const std::string& address, const std::string& anchor = {});
bool IsAlternate(const Node& node);
bool CheckRequiredMarkup(Node& root, Package& package, const Relationships& links);
bool SupportsWordShapeChoice(Node& choice);
Node* SelectBranch(Node& alternate, Package* package = nullptr, const Relationships* links = nullptr);
Node* ChartReference(Node* graphic_data);
Node* EditableChartGroup(Node* chart);
bool HasExtendedChart(Package& package, const Relationships& links, Node* reference);
Node* First(Node* node, Ns ns, std::string_view local);
std::optional<TextOverflow> ReadTextOverflow(Node* body);
std::string Attr(Node* node, std::string_view key, Ns ns = Ns::kOther);
std::string Value(Node* node);
std::optional<uint32_t> DrawingComponentColor(Node* source);
std::optional<SkColor> PresetColor(std::string name);
// Mix with white (tint) or black (shade) in linear light, retaining the given
// fraction of the original color.
SkColor MixDrawingColor(SkColor color, bool tint, float retained);
uint32_t ApplyDrawingColorTransforms(Node* source, uint32_t color);
SlideGradient ReadDrawingGradient(Node* gradient, base::FunctionRef<std::optional<uint32_t>(Node*)> color, Node* inherited = nullptr);
double DrawingPercent(std::string_view value, double fallback, double low, double high);
std::string EmbeddedImage(const Package& package, const Relationships& links, Node* blip, bool svg);
std::string EmbeddedSvg(const Package& package, const Relationships& links, Node* blip);
gfx::RectF PictureSource(Node* fill);
int Units(std::string_view value, double per_pixel, int fallback, int low, int high);
const Relationship* Related(const Relationships& links, std::string_view role);
bool ContentType(const Package& package, const std::string& path, std::string_view suffix);
}  // namespace croffice::ooxml
#endif
