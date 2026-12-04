# crOffice JavaScript SDK 1.30

## runtime (shared)

Scripts receive office as their only SDK entry point. Use one awaited run callback. Writes queue until sync(); reads see the last sync. Changes publish only after a successful script and a document-version check. Run undo, redo, or paragraph insertion as the only edit. Only the entry point for the open document exists. replaceAll counts literal matches before occurrence filtering, numbering from one across paragraphs in document order. wholeWord uses Unicode word boundaries. Read matched, replaced and optional Word pageNumber after sync. Results describe the private snapshot until the editor commits. Call office.report({text}) inside run to return a read-only answer in chat. The final report (1–65536 UTF-16 code units) is published only after the script and any edits succeed. A report alone leaves undo history untouched.

```typescript
type ReplaceOptions = {occurrence?: "all" | "first" | "even" | "odd"; wholeWord?: boolean};
interface ReplacementResult {readonly matched: number; readonly replaced: number; readonly pageNumber?: number;}
type OfficeCommand = "undo" | "redo" | "bold" | "italic" | "strike";
interface OfficeCommands {
  getState(names: OfficeCommand[]): Partial<Record<OfficeCommand, {enabled: boolean; checked?: boolean | null}>>;
  execute(name: OfficeCommand): void;
}
interface OfficeEntry<T> { run(callback: (document: T) => void | Promise<void>): Promise<void>; }
declare const office: {report(result: {text: string}): void; readonly word?: OfficeEntry<WordDocument>; readonly excel?: OfficeEntry<ExcelWorkbook>; readonly slides?: OfficeEntry<SlidePresentation>; readonly commands: OfficeCommands};
```

```js
const api = office.word ?? office.excel ?? office.slides; await api.run(doc => { doc.sync(); });
```

## document (docx)

getCurrentParagraph and getCurrentLine return null without a captured caret. getCurrentLine uses the captured visual line. createDraft opens a new Word tab and must be the only edit; it accepts the same paragraphs as insertParagraphs. getTitleParagraph uses the native title resolver and returns null for an unresolved target. getHeadings uses the effective Word outline level (1–9); omit the level for all headings. Current page and selection refer to the captured document. doc.body.findAll and doc.body.replaceAll search ordinary body paragraphs and body table cells in document order. Header and footer searches use their section story handles. Search uses case-sensitive literals by default. Pass {matchCase:false} to findAll or replaceAll for Unicode case folding. Returned ranges retain original UTF-16 offsets. Accents are significant. For a literal page replacement, call doc.getCurrentPage().replaceAll(needle, replacement) once; inserted text is never searched again by that call. Refresh ranges after changing text. To add a table, call doc.insertTable(3, 8) then doc.sync() for three rows and eight columns. To fill the first row of a new table, pass {headerFill: '#RRGGBB'} as the third argument. Other rows keep their default background. It inserts after the captured editable body paragraph and preserves its text. A document containing a single empty body paragraph also accepts insertion without a caret. In other documents place the caret in the body first. A TOC update needs an existing editable TOC. It uses the final pagination of the script edits, including paragraph styles. Pages updates only the page fields. Chapter handles identify headings within one script, even if titles repeat. Look up both headings, using level and document order to disambiguate duplicates. moveBefore requires siblings under the same parent and preserves nested headings and body content. Refresh the chapter listing after changes to read current titles and order. Chapter searches include the heading, table paragraphs and nested chapters. Pass {includeSubchapters:false} to stop at the first child heading. getComments returns root threads, optionally filtered by resolution; anchors use paragraph handles, snapshot paragraph ids and UTF-16 offsets, or null if unavailable. Replies retain their depth. Call setResolved only when canResolve is true, then sync and query again. getBookmarks() lists named bookmarks with paired boundaries. getRanges() returns their nonempty paragraph ranges in current document order; a point bookmark returns an empty array. Ranges use the current text revision. Reacquire them after text edits. getFormFields() lists form controls bound by the engine in document order. Names preserve the available field name, title or tag and can be empty or repeated. Inspect canFill before setting a value. Checkboxes take booleans, dropdowns take an exact unique display label, editable combo boxes also accept custom text, and text/date inputs use native formatting and validation. Field descriptors reflect the latest sync at discovery; requery after writes, including changes to linked fields. getRevisions() returns recorded changes with a short source excerpt and a paragraph handle where the engine located the change, otherwise null. Review decisions target the captured revision type and ID. After sync, getRevisions omits reviewed handles. Paragraph text and layout are refreshed when the script commits. Read the resulting text in a new run. getCurrentTableRow returns the row of the captured caret in a body table, or null outside a table. The row follows insertions across sync within the same script.

```typescript
type WordSearchOptions = {matchCase?: boolean; wholeWord?: boolean};
interface WordSearch { findAll(needle: string, options?: WordSearchOptions): WordRange[]; replaceAll(needle: string, replacement: string, options?: ReplaceOptions & WordSearchOptions): ReplacementResult; }
interface WordPage extends WordSearch { readonly number: number; readonly sectionIndex: number; getRanges(): WordRange[]; }
interface WordBody extends WordSearch {
  getParagraphs(): WordParagraph[];
  readParagraphs(options?: {fields?: ("text" | "editable" | "alignment" | "paragraphFormat" | "styleId" | "outlineLevel")[]; offset?: number; limit?: number}): Partial<Pick<WordParagraph,"text"|"editable"|"alignment"|"paragraphFormat" | "styleId" | "outlineLevel">>[];
  getTables(): WordTable[];
}
interface WordTableOptions { headerFill?: string; }
type ChapterScope = {includeSubchapters?: boolean};
interface WordChapter {
  readonly title: string; readonly level: number; moveBefore(target: WordChapter): void;
  getParagraphs(options?: ChapterScope): WordParagraph[];
  findAll(needle: string, options?: ChapterScope & WordSearchOptions): WordRange[];
  replaceAll(needle: string, replacement: string, options?: ChapterScope & ReplaceOptions & WordSearchOptions): ReplacementResult;
}
interface CommentPoint {readonly paragraphId: number; readonly paragraph: WordParagraph; readonly offset: number;}
interface WordCommentThread {
  readonly id: string; readonly author: string; readonly text: string; readonly resolved: boolean; readonly canResolve: boolean;
  readonly anchor: {start: CommentPoint; end: CommentPoint} | null;
  readonly replies: readonly {author: string; text: string; depth: number}[];
  setResolved(value: boolean): void;
}
interface WordBookmark {readonly name: string; getRanges(): WordRange[];}
interface WordFormField {readonly id: number; readonly name: string; readonly type: "checkbox"|"dropdown"|"comboBox"|"text"|"date"; readonly value: boolean|string; readonly choices: readonly string[]; readonly canFill: boolean; setValue(value: boolean|string): void;}
type WordRevisionKind = "insert"|"delete"|"runFormat"|"paragraphFormat"|"insertRow"|"deleteRow"|"insertCell"|"deleteCell"|"cellMerge"|"sectionFormat";
interface WordRevisionInfo {readonly id: string; readonly type: WordRevisionKind; readonly author: string; readonly excerpt: string; readonly paragraphId: number|null; readonly paragraph: WordParagraph|null; accept(): void; reject(): void;}
interface WordDocument {
  getFormFields(): WordFormField[];
  getRevisions(): WordRevisionInfo[];
  getBookmarks(): WordBookmark[];
  getChapters(): WordChapter[];
  getComments(options?: {resolved?: boolean}): WordCommentThread[];
  getParagraphStyles(): {id: string; name: string; outlineLevel: number | null}[];
  updateTableOfContents(options?: {mode?: "pages" | "all"}): void;
  readonly body: WordBody;
  readonly sections: readonly WordSection[];
  readonly commands: OfficeCommands;
  createDraft(paragraphs: DraftParagraph[]): void;
  insertTable(rows: number, columns: number, options?: WordTableOptions): WordTable;
  getCurrentTable(): WordTable | null;
  getCurrentTableRow(): WordTableRow | null;
  getCurrentLine(): WordRange | null;
  getTitleParagraph(): WordParagraph | null;
  getCurrentParagraph(): WordParagraph | null;
  getHeadings(level?: number): WordParagraph[];
  getCurrentPage(): WordPage;
  getSelection(): WordRange;
  sync(): void;
}
```

```js
await office.word.run(doc => { const title = doc.getTitleParagraph(); if (!title) throw Error('Select the title first.'); title.range.font.name = 'SimSun'; title.alignment = 'center'; doc.sync(); });
```

## text (docx)

Ranges refer to UTF-16 offsets inside one paragraph. Mixed font values read as null. Font size is in points. Use hex RGB for color. A text assignment is single-line. insertParagraphs replaces the range and must be the only edit; use at most 256 paragraphs and 65,536 UTF-16 units. Role defaults to body for strings. insertTableAfter takes rows, columns and optional {headerFill: '#RRGGBB'} to fill the first row. styleId is the document style identifier (empty if none is resolved). outlineLevel is the effective heading level from 1 to 9, or null for body text. WordRange.getHyperlinks() reads linked text intersecting the range, including read-only paragraphs. Offsets are paragraph-relative UTF-16, start inclusive and end exclusive. Text is clipped to the intersection. Contiguous runs for the same link are grouped; a collapsed range returns no links. Setting baseline changes vertical placement and preserves the original characters. Mixed baseline values read as null. Use range.setHyperlink({bookmark:name}) to link nonempty editable text to an existing paired bookmark. It preserves direct formatting. Field text, text-only protected ranges and tracked documents are excluded.

```typescript
type WordBaseline = "normal"|"superscript"|"subscript";
interface WordFontFormat {
  baseline?: WordBaseline;
  bold?: boolean; italic?: boolean; strike?: boolean; underline?: string;
  name?: string; size?: number; color?: string; highlight?: string | null;
}
interface WordFont {
  get baseline(): WordBaseline|null;
  set baseline(value: WordBaseline);
  get bold(): boolean | null;
  set bold(value: boolean);
  get italic(): boolean | null;
  set italic(value: boolean);
  get strike(): boolean | null;
  set strike(value: boolean);
  get underline(): string | null;
  set underline(value: string);
  get name(): string | null;
  set name(value: string);
  get size(): number | null;
  set size(value: number);
  get color(): string | null;
  set color(value: string);
  get highlight(): string | null;
  set highlight(value: string | null);
}
type DraftParagraph = string | {role: "title" | "heading" | "body" | "signature"; text: string};
interface WordHyperlink {readonly type:"bookmark"|"external"; readonly target:string; readonly tooltip:string; readonly text:string; readonly start:number; readonly end:number;}
interface WordRange extends WordSearch {
  setHyperlink(target: {bookmark: string}): void;
  getHyperlinks(): WordHyperlink[];
  text: string;
  readonly font: WordFont;
  setFormat(format: WordFontFormat): void;
  insertParagraphs(paragraphs: DraftParagraph[]): void;
  insertTableAfter(rows: number, columns: number, options?: WordTableOptions): WordTable;
}
interface WordParagraphFormat {
  leftIndent?: number; rightIndent?: number; leftIndentCharacters?: number; rightIndentCharacters?: number;
  firstLineIndent?: number; hangingIndent?: number; spaceBefore?: number; spaceAfter?: number;
  lineSpacing?: number; lineSpacingPoints?: number; contextualSpacing?: boolean; keepWithNext?: boolean; pageBreakBefore?: boolean;
}
interface WordParagraph {
  readonly styleId: string; readonly outlineLevel: number | null;
  setStyle(styleId: string): void;
  readonly editable: boolean; readonly text: string; readonly range: WordRange;
  alignment: "left" | "center" | "right" | "justified" | "Justified";
  readonly paragraphFormat: Readonly<WordParagraphFormat & {firstLineCharacters?: number; minimumLineSpacingPoints?: number}>;
  setParagraphFormat(format: WordParagraphFormat): void;
  getRange(start: number, end: number): WordRange;
}
```

```js
await office.word.run(doc => { for (const r of doc.getCurrentPage().findAll('WTL')) r.font.bold = true; doc.sync(); });
```

## sections (docx)

Section indices are zero-based. Page setup dimensions and margins use points. Header/footer kinds are default, first and even. makeIndependent separates an inherited story. setText sets the entire header or footer for this section and kind; replacing rich content or enabling even stories requires confirmation. Cell coordinates within Word tables are zero-based. insertTable returns a handle immediately. writeMatrix takes rectangular single-line strings and replaces cell text, leaving additional paragraphs empty. Address a merged cell only once per matrix. Row formatting applies once per logical cell. Call sync before reading paragraphs of newly inserted cells. Example: await office.word.run(doc => { const t = doc.insertTable(8, 3); t.writeMatrix(0, 0, [["Name", "Team", "Date"]]); t.getRow(0).setFormat({fill:"#4B5320",font:{bold:true,color:"#FFFFFF"}}); doc.sync(); }); readMatrix() reads the whole Word table in one call. To read a rectangle, pass zero-based row and column followed by row and column counts (at most 65536 positions per call). Merged cells contain text only at the top-left coordinate, including when reading a slice. Covered and omitted grid positions are null, empty cells are the empty string, and multiple paragraphs in a cell are joined by newlines. Sync pending edits before reading. appendColumn adds an independent final grid column with the supplied first-row header and blank cells below. appendRow adds independent cells from left to right; omitted trailing values are blank. Sync before accessing new cells or looking up newly queued headers. getColumnByHeader matches trimmed first-row text case-sensitively, returns null for a missing header, and rejects duplicate matches. setRepeatHeaderRows takes a count of consecutive leading rows; zero clears repetition. Structural edits require an editable Word body table with tracked changes off. Appending columns requires rows that reach the final grid column. A named column accepts setValues(strings,{startRow}). startRow is a zero-based table row and defaults to 1, preserving the first-row header. Supply a nonempty contiguous list that fits existing rows. Omitted and covered merge positions reject the write. Other rows keep their contents. findRows matches all named fields by exact cell text (case-sensitive AND), skipping the first header row and covered cells. Named fields use unique, trimmed first-row headers. Use a single match for a single requested row. A row handle and its zero-based index follow the same row across sync. setValues updates only supplied fields. insertBefore/insertAfter insert real rows using the reference row for formatting. Supply a header-keyed record or positional text array; omitted cells start empty. Vertical merges crossing the insertion continue through the new row and cannot receive new text there. Sync before querying updated values or row positions. row.getValues(["Time","Agenda"]) reads the requested fields from one row using unique first-row headers. The returned record uses the supplied names as keys. A blank cell returns an empty string, a covered or omitted cell returns null, and paragraphs within a cell are joined with newlines. Sync queued writes before reading.

```typescript
type StoryKind = "default" | "first" | "even";
interface WordStory extends WordSearch { getParagraphs(): WordParagraph[]; makeIndependent(): void; setText(text: string): void; }
interface WordMargins { left: number; right: number; top: number; bottom: number; header: number; footer: number; landscape: boolean; }
interface WordSection {
  getPageSetup(): WordMargins & {width: number; height: number};
  setPageSetup(patch: Partial<WordMargins> & {paper?: "A4" | "Letter"}): void;
  getHeader(kind?: StoryKind): WordStory;
  getFooter(kind?: StoryKind): WordStory;
}
interface WordCellFormat {fill?: string; font?: WordFontFormat;}
interface WordCell {getParagraphs(): WordParagraph[]; setFormat(format: WordCellFormat): void;}
interface WordTableColumn { readonly index: number; setValues(values: readonly string[], options?: {startRow?: number}): void; setFormat(format: WordCellFormat): void; }
type WordRowValues = Readonly<Record<string,string>>;
interface WordTableRow {readonly index: number; getValues(columns: readonly string[]): Readonly<Record<string,string|null>>; setFormat(format: WordCellFormat): void; setValues(values: WordRowValues): void; insertBefore(values: WordRowValues | readonly string[]): void; insertAfter(values: WordRowValues | readonly string[]): void;}
interface WordTable {
  appendColumn(options?: {header?: string}): void;
  appendRow(values?: string[]): void;
  getColumnByHeader(header: string): WordTableColumn | null;
  setRepeatHeaderRows(count: number): void;
  readonly rowCount: number; readonly columnCount: number;
  getCell(row: number, column: number): WordCell | null;
  findRows(criteria: WordRowValues): WordTableRow[];
  getRow(row: number): WordTableRow;
  readMatrix(row?: number, column?: number, rows?: number, columns?: number): (string | null)[][];
  writeMatrix(row: number, column: number, values: string[][]): void;
}
```

```js
await office.word.run(doc => { doc.sections[0].getHeader('first').replaceAll('Draft', 'Final'); doc.sync(); });
```

## worksheets (xlsx)

getSelectedRange returns the captured contiguous selection on the active worksheet, or null. getUsedRange returns a bounding rectangle of stored content, formulas or explicitly styled cells, or null on an empty sheet. Coordinates use A1 notation. A used rectangle can exceed the per-operation limit: read it in chunks. Pass {contentsOnly:true} to exclude style-only cells. addWorksheet(name) returns a handle immediately and becomes discoverable after sync. The workbook validates names case-insensitively, including hidden sheets. All sheet creations and writes in one script publish together and undo together. writeMatrix starts at one A1 cell, sizes the destination to the nonempty rectangular array and writes literal values (including strings starting with =); up to 65536 cells per call. getSelectedRanges returns every captured area, or an empty list. getWorksheets lists visible tabs; getHiddenWorksheets lists ordinarily hidden tabs. moveTo uses a one-based visible tab position. Saved handles retain their sheet identity after rename and moves. Changes are observable after sync. For example, for (const r of book.getSelectedRanges()) r.setFormat({numberFormat:"0.00%"}). To resize columns B through D use sheet.getRange("B1:D1").setColumnWidth(18). getPivotTables lists the report name and result range at discovery. refresh recalculates that report from its supported workbook source, including earlier queued edits. Retrieve the list again after refreshing to read new result bounds. getNamedRange uses worksheet-local names before workbook names. It returns the actual target range (worksheetName and address), or null for unavailable names, expressions, hidden targets or nonrectangular references. Queue worksheet or workbook recalculate after input changes, then sync before reading supported formula results. Worksheet recalculation uses worksheet scope; use workbook recalculation for cross-sheet dependencies. getNamedRanges() lists resolvable rectangular names on visible target worksheets, with original spelling. Local names of this worksheet come first, followed by workbook names. If the scopes contain the same spelling both entries appear. Each worksheetName and address identifies its actual destination, including for a shadowed workbook name. getOutlineGroups lists existing row and column outline groups. first and last are inclusive detail coordinates; summary identifies the adjacent summary row or column (all one-based). setCollapsed(true) collapses and false expands. Repeating the same state is a no-op. Re-enumerate after sync to read the current state. pivot.getFields() lists row, column, value and report-filter fields in declaration order within each role. Names preserve captions and case. Value fields include their aggregation. Filter selectedItems is null when the engine cannot resolve the selection. For an editable report filter, use its exact field name and unique availableItems labels with pivot.setFilterItems(field,items). Supply a nonempty final selection; supplying every label selects all. A changed selection refreshes that pivot in the same edit. Unavailable filters have canSetFilterItems false; duplicate labels and unsupported refreshes reject the edit. On visible worksheets getView returns the effective gridline visibility. setView changes only the supplied options. Page layout uses print gridlines, so setting a different gridline value in that mode fails. Sync before reading the resulting view. See worksheetCharts for native chart creation, source ranges, placement and updates. getFreezePanes returns frozen top-row and left-column counts. A normal split has zero frozen rows and columns. setFreezePanes replaces the pane configuration; use {rows:0,columns:0} to remove it. Leave at least one scrollable row and column. Switch out of page layout before freezing.

```typescript
interface ExcelWorkbook {
  getSelectedChart(): ExcelChart | null;
  recalculate(): void;
  readonly commands: OfficeCommands;
  getWorksheets(): ExcelWorksheet[];
  addWorksheet(name: string): ExcelWorksheet;
  getWorksheet(name: string): ExcelWorksheet;
  getActiveWorksheet(): ExcelWorksheet;
  getSelectedRange(): ExcelRange | null;
  getSelectedRanges(): ExcelRange[];
  getHiddenWorksheets(): ExcelWorksheet[];
  sync(): void;
}
interface ExcelPivotField {readonly role: "row"|"column"|"value"|"filter"; readonly name: string; readonly sourceName: string; readonly aggregation: string|null; readonly availableItems: readonly string[]|null; readonly canSetFilterItems: boolean; readonly selectedItems: readonly string[]|null;}
interface ExcelPivotTable {readonly name: string; readonly address: string; getFields(): ExcelPivotField[]; setFilterItems(field: string, items: readonly string[]): void; refresh(): void;}
interface ExcelNamedRange {readonly name: string; readonly scope: "worksheet" | "workbook"; readonly worksheetName: string; readonly address: string;}
interface ExcelOutlineGroup {readonly axis: "row" | "column"; readonly summary: number; readonly first: number; readonly last: number; readonly collapsed: boolean; setCollapsed(collapsed: boolean): void;}
type ExcelSheetViewMode = "normal" | "pageLayout" | "pageBreakPreview";
interface ExcelSheetView {readonly mode: ExcelSheetViewMode; readonly showGridLines: boolean;}
interface ExcelWorksheet {
  getFreezePanes(): {rows:number; columns:number};
  setFreezePanes(panes:{rows:number; columns:number}): void;
  getCharts(): ExcelChart[];
  addChart(options: ExcelChartOptions): ExcelChart;
  getView(): ExcelSheetView;
  setView(view: Partial<ExcelSheetView>): void;
  getOutlineGroups(): ExcelOutlineGroup[];
  getNamedRanges(): ExcelNamedRange[];
  getNamedRange(name: string): ExcelRange | null;
  recalculate(): void;
  getPivotTables(): ExcelPivotTable[];
  getTable(name: string): ExcelTable;
  readonly name: string;
  rename(name: string): void;
  moveTo(position: number): void;
  setHidden(hidden: boolean): void;
  setTabColor(color: string | null): void;
  getUsedRange(options?: {contentsOnly?: boolean}): ExcelRange | null;
  writeMatrix(start: string, values: ExcelValue[][]): void;
  getTables(): ExcelTable[];
  getRange(address: string): ExcelRange;
}
```

```js
await office.excel.run(book => { const sheet = book.getActiveWorksheet(); sheet.getRange('C6').setFormulas([['=SUM(C1:C5)']]); book.sync(); });
```

## cells (xlsx)

Range reads/writes and formatting support up to 65,536 cells per call. Use matching rectangular matrices. Formulas start with =. The format patch sets absolute values; color and fill take #RRGGBB. A protected or merged non-anchor cell can reject the complete edit. numberFormat accepts Excel format codes, e.g. 0.00%. summarize visits stored cells without the matrix size limit; it includes numeric formula results, skips nonnumeric values and fails for unavailable formula results. Empty numeric sets have count and sum zero, other metrics null. Defaults to sum, average and count. getFormat reads base cell formatting; mixed fields or absent colors are null. Conditional and table overlays are excluded. fillFormula uses the top-left as the formula origin; relative references shift in both axes. copyFrom snapshots an equally sized source (including overlap); values copy typed results and clear corresponding blanks, formulas copy only formula cells and translate references, formats copy the base cell style. Errors/unavailable results cannot be pasted as values. findAll returns row-major A1 addresses (default first 1000; limit up to 65536). Search and replacement affect text constants only. Matching is case-sensitive, whole-cell by default; wholeCell:false matches literal substrings. matched/replaced count cells after sync. rowCount counts populated rows within the supplied range, including a header if selected. Font size is in points (1–409). visibleOnly().summarize() excludes manually hidden rows, filtered-out rows and hidden columns. clearContents({kind:"constants"}) clears stored constants, including text, numbers and booleans, and retains formulas and formatting. setRowHeight affects every intersecting row in points (0 < height <= 409.5); setColumnWidth affects intersecting columns in Excel character-width units (0 < width <= 255). A single sizing request covers at most 65,536 tracks. getFormulaErrors returns formula cells with typed calculation errors or valid saved error caches, including each A1 address, error code and formula (null if unavailable or hidden). Text constants, error-looking string results and unevaluated cells are skipped. Recalculate and sync first when fresh results are requested. A result exceeding the response limit requires a smaller rectangle. On a single cell getDataValidation returns its declared rule or null when no rule exists. For list rules choices contains the currently resolved options; [] means an empty list and null means unresolved. Other rule types have null choices. getMergedAreas() returns each intersecting merge once, with its full A1 address and top-left anchor, including anchors outside the queried range. autoFitColumns({maxWidth}) measures nonempty visible unmerged cells in the rectangle and sizes their entire columns. Empty and hidden columns keep their widths. The optional cap uses the same character units as setColumnWidth, default 255. getNotes() returns legacy cell notes in row and column order with address, author and text. Threaded comments are excluded. getHyperlinks() includes declared links intersecting the range and resolved HYPERLINK formulas. Each source rectangle appears once with its full address. Internal links identify a worksheet and cell. External links report their URL. getConditionalFormats() lists intersecting rules in priority order with full source areas, stopIfTrue and any resolved fill/font color. supported describes SDK interpretation of comparison, formula, duplicate or unique rules; other rule kinds retain their type and priority. Formulas are returned as stored. On a single cell getSuggestedAggregateRange() returns the contiguous numeric range above it or, failing that, to its left; null means no candidate. adjustDecimalPlaces(delta) accepts an integer from -30 to 30 and follows the toolbar display format, including currency, percent and value-specific General precision. Read modified/skipped after sync. Non-anchor merged cells and formats that cannot be adjusted further are skipped. A zero delta is a no-op. readPage reads the entire rectangle in worksheet order, including empty and hidden rows, without interpreting the first row as headers. Each returned row carries its one-based worksheet rowNumber and only the requested field arrays, with the same cell semantics as read(). The default field is values. Start with a null or omitted cursor; pass nextCursor back for the same range until null. limit counts rows (default up to 256); each page is limited to 65536 cells. A page may end early at the text budget; request fewer columns if a single row exceeds it. visibleOnly().readPage(options) uses the same cursor protocol, counting visible rows and returning only visible columns. columnAddresses lists the worksheet column letters corresponding to the field arrays. Visible blank rows are included. An entirely hidden rectangle returns no rows and a null cursor. setDataValidation writes an in-cell dropdown over this rectangle. Rules outside the rectangle retain their coverage. Supply nonempty text choices without commas or control characters. The inline list including delimiters and doubled quotes is limited to 255 UTF-16 code units. allowBlank defaults to true. Sync before reading back the rule.

```typescript
type SummaryMetric = "rowCount" | "count" | "sum" | "average" | "min" | "max";
type ExcelValue = number | string | boolean | null;
type ExcelHyperlink = {readonly address:string; readonly tooltip:string} & ({readonly type:"internal"; readonly worksheetName:string; readonly targetAddress:string; readonly url:null} | {readonly type:"external"; readonly worksheetName:null; readonly targetAddress:null; readonly url:string});
interface ExcelFormat {bold?: boolean; italic?: boolean; name?: string; size?: number; underline?: "none"|"single"|"double"|"singleAccounting"|"doubleAccounting"; color?: string; fill?: string; numberFormat?: string; horizontalAlignment?: "general"|"left"|"center"|"right"|"fill"|"justify"|"distributed"|"centerContinuous"; verticalAlignment?: "top"|"center"|"bottom"|"justify"|"distributed"; wrapText?: boolean;}
interface ExcelFormulaError {readonly address: string; readonly code: string; readonly formula: string | null;}
interface ExcelDataValidation {readonly type: "any" | "list" | "whole" | "decimal" | "textLength" | "date" | "time" | "custom" | "unknown"; readonly allowBlank: boolean; readonly choices: string[] | null;}
interface ExcelConditionalFormat {readonly type:string; readonly supported:boolean; readonly priority:number; readonly stopIfTrue:boolean; readonly areas:readonly string[]; readonly operator:string|null; readonly formulas:readonly string[]; readonly format:{readonly fill?:string; readonly color?:string};}
interface ExcelRangePageRow {readonly rowNumber: number; readonly values?: ExcelValue[]; readonly formulas?: (string | null)[]; readonly text?: string[];}
type ExcelReadPageOptions = {fields?: ("values" | "formulas" | "text")[]; limit?: number; cursor?: number | null};
interface ExcelRange {
  setDataValidation(rule:{type:"list"; choices:readonly string[]; allowBlank?:boolean}): void;
  crossTab(options: ExcelCrossTabOptions): ExcelValue[][];
  readPage(options?: ExcelReadPageOptions): {rows: ExcelRangePageRow[]; nextCursor: number | null};
  getSuggestedAggregateRange(): ExcelRange|null;
  adjustDecimalPlaces(delta:number): {readonly modified:number; readonly skipped:number};
  readonly worksheetName: string;
  readonly address: string;
  setRowHeight(points: number): void;
  setColumnWidth(characters: number): void;
  visibleOnly(): {readPage(options?: ExcelReadPageOptions): {rows: ExcelRangePageRow[]; nextCursor: number | null; columnAddresses: string[]}; summarize(metrics?: SummaryMetric[]): ExcelMetrics};
  clearContents(options?: {kind?: "constants"}): void;
  selectColumns(names: readonly string[]): ExcelProjection;
  read(options?: {fields?: ("values" | "formulas" | "text")[]}): {values?: ExcelValue[][]; formulas?: (string | null)[][]; text?: string[][]};
  setValues(matrix: ExcelValue[][]): void;
  setFormulas(matrix: string[][]): void;
  setFormat(patch: ExcelFormat): void;
  getMergedAreas(): {readonly address: string; readonly anchor: string}[];
  autoFitColumns(options?: {maxWidth?: number}): void;
  getHyperlinks(): ExcelHyperlink[];
  getConditionalFormats(): ExcelConditionalFormat[];
  getNotes(): {readonly address: string; readonly author: string; readonly text: string}[];
  getFormulaErrors(): ExcelFormulaError[];
  getDataValidation(): ExcelDataValidation | null;
  getFormat(): {[K in keyof Required<ExcelFormat>]: ExcelFormat[K] | null};
  fillFormula(formula: string): void;
  copyFrom(source: ExcelRange, options: {mode: "values" | "formulas" | "formats"}): void;
  findAll(needle: string, options?: {wholeCell?: boolean; limit?: number}): string[];
  replaceAll(needle: string, replacement: string, options?: {wholeCell?: boolean}): ReplacementResult;
  getColumnByHeader(name: string, headerRow?: number): ExcelRange | null;
  where(condition: ExcelCondition): ExcelRows;
  groupBy(key: string, column: string, metrics?: SummaryMetric[]): ExcelGroup[];
  summarize(metrics?: SummaryMetric[]): Partial<Record<SummaryMetric, number | null>>;
}
```

```js
await office.excel.run(book => { const s = book.getActiveWorksheet(); s.getRange('D2:D500').fillFormula('=B2*$F$1'); book.sync(); });
```

## slides (pptx)

getSelectedSlide returns the slide captured at invocation, with a one-based number. getTextShapes returns slide-local text shapes in document order. Shape ids are snapshot-local. Text joins paragraphs with newlines; replacements stay within individual paragraphs. Matching read-only text rejects the transaction. Use slide.replaceAll for all local text shapes or shape.replaceAll for one shape. getSlides includes hidden slides in deck order. Slide positions and moveTo are one-based; handles retain slide identity after sync. Selected shape refers to the shape selected when the command opened. Applying fill requires a fillable shape. alignToSlide aligns the captured movable shape to the slide using its transformed bounds. Specify at least one axis; vertical center is middle. getShapes enumerates placed slide-local objects. Inspect name, type, text and transformed bounds in slide DIPs to distinguish duplicate names; canFill and canAlign describe supported operations. Re-enumerate after sync for current geometry. Shape ids remain valid during this script. For an editable shape or text box containing exactly one paragraph, use shape.setText(text) with text, including the empty string. Newlines become DrawingML soft line breaks in that same paragraph. It also fills an empty title paragraph without searching for old text. Paragraph formatting is preserved and replacement text inherits formatting at the insertion point. getShapes() exposes canSetText. Refresh the list after sync to read the new text. getTitleShape returns the first placed slide-local title or centered-title placeholder, including roles inherited from the layout. A slide without one returns null. Check canSetText before replacing a title. getSpeakerNotes() returns speaker-note paragraphs in order, preserving internal line breaks; a slide without notes returns an empty array. For an editable picture, setSize takes exactly one local dimension in DIP (1 to 100000) and preserves aspect ratio. Requery getShapes() after sync for updated slide-space bounds. moveBy uses signed integer slide-space DIP offsets (right/down are positive). Check canMove. Moves accumulate in queue order and compose with setSize and alignToSlide. Discover slide-local chart handles with getCharts(). Read series and category labels first and disambiguate repeated names. Indices are zero-based. hasValueSource identifies a numeric range in the embedded workbook. setValues writes finite numbers to existing points, subject to workbook edit restrictions; each source cell can be targeted once per call. Data with no mapped embedded range is read-only. After sync reads reflect staged values; a successful script commits the workbook and chart caches together. For pieces or blocks, use location.fillableShapeCounts (current slide, non-title shapes, grouped by DrawingML geometry) to interpret the request. Inspect slide.getShapes() at execution: filter s.canFill, s.type === 'shape', !s.isTitle. Match the requested count and geometry from the slide, including unnamed SmartArt. For example, three pie shapes can be the three pieces; restrict to rect/roundRect only for explicitly rectangular objects. Exclude overlaid text boxes unless requested. When the targets are ambiguous, report the candidates and ask which to edit. Distribute palette colors across matching shapes in spatial order; for a shaded palette use a light and dark shade of each shape's own color. setFill('#EA4335') is solid; setFill({gradient:['#F28B82','#EA4335'],angle:45}) blends smoothly; setFill({bands:['#EA4335','#FBBC04','#34A853'],angle:0}) makes hard bands. For a shape with canSetOutline use shape.setOutline({color:'#4285F4',width:2}) for a blue 2 px border. Slide px are DIPs at 96 DPI. Supply color, width (0.1 to 512), or both; omitted properties retain their current values. Queue setFill and setOutline on each target inside the same run before deck.sync(). geometry is the DrawingML preset name or null. isSmartArt identifies a projected diagram member. canFill indicates a writable source. Pass 2 to 16 #RRGGBB colors. Gradient stops are evenly spaced from the start to the end. Bands have equal widths and sharp boundaries. The optional clockwise angle is an integer from 0 to 359 degrees; 0 runs left to right.

```typescript
interface SlideTextShape {readonly id: number; setText(text: string): void; readonly text: string; replaceAll(needle: string, replacement: string, options?: ReplaceOptions): ReplacementResult;}
interface SlideShapeActions {readonly id: number; readonly canFill: boolean; readonly canMove:boolean; moveBy(delta:{x:number; y:number}): void; readonly canResize: boolean; setSize(size: {width:number; height?:never}|{height:number; width?:never}): void; setText(text: string): void; readonly canSetOutline: boolean; setOutline(options: {color: string; width?: number} | {color?: string; width: number}): void; setFill(fill: string | {bands: readonly string[]; gradient?: never; angle?: number} | {gradient: readonly string[]; bands?: never; angle?: number}): void; alignToSlide(axes: {horizontal?: "left"|"center"|"right"; vertical?: "top"|"middle"|"bottom"}): void}
interface SlideShape extends SlideShapeActions {
  readonly name: string; readonly type: "shape" | "textBox" | "group" | "picture" | "connector" | "table" | "chart" | "graphic";
  readonly canSetText: boolean;
  readonly text: string; readonly geometry: string | null; readonly isTitle: boolean; readonly isSmartArt: boolean; readonly canAlign: boolean;
  readonly bounds: {x: number; y: number; width: number; height: number};
}
interface SlideChartSeries { readonly index:number; readonly name:string; readonly hasValueSource:boolean; readonly categories:readonly string[]; readonly values:readonly (number|null)[]; }
interface SlideChart { readonly id:number; readonly name:string; readonly title:string; readData():SlideChartSeries[]; setValues(points:readonly {seriesIndex:number; pointIndex:number; value:number}[]):void; }
interface PresentationSlide {readonly number: number; readonly name: string; readonly hidden: boolean; moveTo(position: number): void; setHidden(hidden: boolean): void; rename(name: string): void; getCharts(): SlideChart[]; getSpeakerNotes(): string[]; getTitleShape(): SlideShape | null; getShapes(): SlideShape[]; getSelectedShape(): SlideShapeActions | null; getTextShapes(): SlideTextShape[]; replaceAll(needle: string, replacement: string, options?: ReplaceOptions): ReplacementResult;}
interface SlidePresentation {readonly commands: OfficeCommands; getSlides(): PresentationSlide[]; getSelectedSlide(): PresentationSlide; sync(): void;}
```

```js
await office.slides.run(deck => {
  const pieces = deck.getSelectedSlide().getShapes()
    .filter(s => s.canFill && s.canSetOutline && s.type === 'shape' && !s.isTitle && s.geometry === 'pie')
    .sort((a, b) => a.bounds.y - b.bounds.y || a.bounds.x - b.bounds.x);
  if (pieces.length === 3) {
    const gradients = [['#F28B82', '#EA4335'], ['#FDE293', '#FBBC04'], ['#81C995', '#34A853']];
    pieces.forEach((s, i) => {
      s.setFill({gradient: gradients[i], angle: 45});
      s.setOutline({color: '#4285F4', width: 2});
    });
  } else {
    office.report({text: 'Expected three editable sectors; found ' + pieces.length + '.'});
  }
  deck.sync();
});
```

## rows (xlsx)

For a formal table use getTables(), getColumn(name), where or groupBy. getDataRange/getColumn omit header and totals, returning null when empty. For ordinary ranges the first row supplies headers. getColumnByHeader accepts an optional absolute worksheet headerRow. Names ignore case, unknown or duplicate names throw. Queries stream populated data rows (including hidden rows), omit entirely blank rows and do not change the sheet filter. Conditions combine with AND, compare typed scalars without conversion; contains is a literal text test. Numeric metrics skip nonnumbers. rowCount counts matching records including blank amounts; count counts numeric amounts. Query results may be written with setValues. After queued edits, sync before reading. Use selectColumns(names) on a table, header range or filtered rows. readPage returns rows in source order, with one-based worksheet rowNumber and typed values in requested order. Pass nextCursor unchanged to the same projection until null; keep source data unchanged while paging. Page capacity is at most 65536 returned cells. Results may be shorter for large text payloads. Append up to 65,536 cells using formal column names. Omit calculated columns. Set filters with a nonempty list of display strings, including an empty string for blanks. Sorting uses visible data rows and preserves the totals row. Sort keys are in priority order. visibleRows excludes filtered-out and manually hidden rows, retains requested columns and original worksheet row numbers, and composes with where, selectColumns, summarize and groupBy. getFilters returns saved criteria by column; kind and attributes use SpreadsheetML names. For a plain value list (canExtendValues), union its values with the new values before calling setFilterValues; the empty string includes blanks. getSort returns null if absent, else keys in priority order. Only when canExtend is true, map each key to {column,order} and append a new value key on a different column. Use reapplySort for saved complex rules. updateRowsByKey takes one nonblank typed key per record, and literal values for the columns to update. Text keys preserve case and leading zeros. All records must match, the key column must be populated and unique throughout the data rows, and calculated columns cannot be overwritten. Hidden rows are included. After sync, matched and modified count records and changed rows, respectively. rows.setFormat(columns,format) applies an ExcelFormat patch to those named columns on matching populated data rows. visibleRows() also respects hidden rows. Limit 65536 targeted cells per call. After sync, matched counts rows and modified counts changed cells. rows.setValues(record) updates named columns on the populated rows matching all filters at execution. It freezes the matching rows before writing, including when a target is a filter column. Strings are literal, null clears a cell. Limits, visibility, atomicity and result counts follow rows.setFormat. fillFormula targets one named column and requires the same-sheet A1 origin where the supplied formula is written conceptually. Relative references translate from that origin to the actual worksheet row, including gaps; absolute references stay fixed. After sync read matched rows and modified cells. upsertRowsByKey matches typed keys over the entire data body, including filtered rows. Text keys are case-sensitive and distinct from numbers. Both source and input keys must be unique and nonempty. Existing rows update only supplied non-key fields; new rows append in input order before any totals row using normal table extension rules. A key-only record ensures the row exists. Read inserted, modified and unchanged after sync; each input record counts once. Validation or extension failure rejects the script as a whole. reapplyFilters refreshes row visibility against all saved table criteria following edits and does nothing when there are no criteria. setColorFilter replaces the criterion on one named column with an exact #RRGGBB fill or font filter and preserves criteria on other columns. Use clearFilter(column) to remove it. setCustomFilter persists one comparison or two comparisons joined with AND or OR on a named column and keeps criteria on other columns. For numeric thresholds supply a finite number. contains takes a literal substring; wildcard characters in contains, eq and ne strings are escaped. Comparisons use native Excel filter semantics. Call clearFilter(column) to remove the rule. For an inclusive interval use table.setCustomFilter("Amount",{logic:"and",conditions:[{op:"gte",value:10000},{op:"lte",value:50000}]}). Setting a filter replaces the previous rule on that column. setTopBottomFilter("Sales",{direction:"top",count:10}) keeps the highest numeric items in original row order, including all ties at the cutoff. Use direction:"bottom" for the lowest. count is a whole number from 1 to 500 for items or from 1 to 100 with percent:true. Reapply after changing source values to recalculate the cutoff. crossTab groups records by two named columns, in order of first appearance. The matrix starts with a header row and a row-key column. Missing combinations are zero. Use metric:"rowCount" to count records or metric:"sum" with value naming a numeric column. Empty input returns just the row-header cell. Supports where and visibleRows. Output limit is 65536 cells.

```typescript
type ExcelCrossTabOptions = {rows: string; columns: string} & ({metric?: "rowCount"; value?: never} | {metric: "sum"; value: string});
interface ExcelProjection {readPage(options?: {limit?: number; cursor?: number | null}): {rows: {rowNumber: number; values: ExcelValue[]}[]; nextCursor: number | null};}
type ExcelMetrics = Partial<Record<SummaryMetric, number | null>>;
type ExcelGroup = ExcelMetrics & {key: ExcelValue};
interface ExcelCondition {column: string; op?: "eq"|"ne"|"lt"|"lte"|"gt"|"gte"|"contains"; value: ExcelValue;}
interface ExcelRows {crossTab(options: ExcelCrossTabOptions): ExcelValue[][]; fillFormula(column:string, formula:string, options:{origin:string}): {readonly matched:number; readonly modified:number}; setValues(record: Readonly<Record<string,ExcelValue>>): {readonly matched:number; readonly modified:number}; setFormat(columns: readonly string[], format: ExcelFormat): {readonly matched:number; readonly modified:number}; selectColumns(names: readonly string[]): ExcelProjection; where(condition: ExcelCondition): ExcelRows; summarize(column: string, metrics?: SummaryMetric[]): ExcelMetrics; groupBy(key: string, column: string, metrics?: SummaryMetric[]): ExcelGroup[];}
interface ExcelFilterRule {column: string; kind: string; values: string[]; canExtendValues: boolean; attributes: Record<string,string>; details: {kind: string; attributes: Record<string,string>}[];}
interface ExcelSortState {keys: {column: string | null; order: "ascending" | "descending"; by: string; attributes: Record<string,string>}[]; attributes: Record<string,string>; canExtend: boolean;}
type ExcelFilterComparison = {op: "eq"|"ne"|"lt"|"lte"|"gt"|"gte"; value: string|number} | {op: "contains"; value: string};
interface ExcelTable {
  crossTab(options: ExcelCrossTabOptions): ExcelValue[][];
  visibleRows(): ExcelRows;
  getFilters(): ExcelFilterRule[];
  getSort(): ExcelSortState | null;
  appendRows(records: ReadonlyArray<Readonly<Record<string, ExcelValue>>>): void;
  updateRowsByKey(keyColumn: string, records: ReadonlyArray<Readonly<Record<string, ExcelValue>>>): {readonly matched: number; readonly modified: number};
  upsertRowsByKey(keyColumn: string, records: ReadonlyArray<Readonly<Record<string, ExcelValue>>>): {readonly inserted: number; readonly modified: number; readonly unchanged: number};
  setFilterValues(column: string, values: readonly string[]): void;
  setCustomFilter(column: string, condition: ExcelFilterComparison | {logic: "and"|"or"; conditions: readonly [ExcelFilterComparison, ExcelFilterComparison]}): void;
  setTopBottomFilter(column: string, options: {direction: "top"|"bottom"; count: number; percent?: boolean}): void;
  setColorFilter(column: string, options: {by: "fill" | "font"; color: string}): void;
  reapplyFilters(): void;
  clearFilter(column: string): void;
  sortBy(keys: readonly {column: string; order?: "ascending" | "descending"}[]): void;
  reapplySort(): void;
  selectColumns(names: readonly string[]): ExcelProjection; readonly columnNames: readonly string[]; readonly name: string; readonly address: string; getDataRange(): ExcelRange | null; summarize(column: string, metrics?: SummaryMetric[]): ExcelMetrics; getColumn(name: string): ExcelRange | null; where(condition: ExcelCondition): ExcelRows; groupBy(key: string, column: string, metrics?: SummaryMetric[]): ExcelGroup[];
}
```

```js
await office.excel.run(book => {
  const table = book.getActiveWorksheet().getTables().find(t => t.name === 'Orders');
  if (!table) throw Error('Orders table is missing.');
  const columns = ['Order ID', 'Customer', 'Amount'];
  const source = table.visibleRows().where({column:'Status', value:'Unpaid'}).selectColumns(columns);
  const output = book.addWorksheet('Unpaid orders');
  output.writeMatrix('A1', [columns]);
  let cursor = null, row = 2;
  do {
    const page = source.readPage({limit:256, cursor});
    if (page.rows.length) output.writeMatrix('A' + row, page.rows.map(r => r.values));
    row += page.rows.length;
    cursor = page.nextCursor;
    book.sync();
  } while (cursor !== null);
});
```

## worksheetCharts (xlsx)

getCharts lists chart objects recognized by the worksheet drawing reader. Use the worksheet and its drawing id to distinguish repeated titles. type is other for other chart families. source is null unless all series form one header row and contiguous category/value columns. placement reports the two worksheet cell anchors or null for other anchor kinds and grouped charts. A grouped chart has no independent worksheet placement. addChart binds the first column as categories and the top row as series names; each remaining column is a numeric series. Pass a range on any visible worksheet in this workbook. The source must contain at least two rows and columns, at most 255 series, 32768 data rows and 65536 cells. Use existing range queries and writeMatrix to summarize detail records first. Placement uses the top-left edges of two cells, in increasing row and column order. If omitted, placement is chosen automatically. New handles can queue further edits immediately; sync before reading their properties. setSource rebinds a two-dimensional column chart; update changes only supplied properties. Use getCharts again after changes through another handle. Edits publish and undo with the other operations in the same run. book.getSelectedChart() returns the worksheet chart selected at submission, or null. readData() returns the rendered series in display order using current worksheet values after sync, with zero-based indices and null for missing numbers. Up to 65536 points. update({legend:{position:"bottom"},dataLabels:{showValue:true}}) positions the legend and shows values on a vertical column chart. A legend position shows the legend. Use legend:{visible:false} to remove it or {visible:true} to show it. Removing a legend also removes its legend-specific formatting. Label changes retain formatting and custom label text. On a vertical column chart, categoryAxis.labelRotation accepts whole degrees from -90 to 90. Use 90 for clockwise vertical category labels, -90 for counterclockwise, or 0 for horizontal. The axis title and data labels keep their formatting. On a text category axis labelInterval:2 displays every second label while retaining rotation. On a linear value axis set minimum, maximum and majorUnit individually; null restores the automatic setting for that field. A date axis uses calendar units and does not accept labelInterval. Logarithmic bounds must be positive; explicit majorUnit is for linear axes. On clustered and stacked column charts getSeries() includes series hidden by worksheet filtering and returns chart-local DrawingML IDs and resolved names. Match a requested name uniquely before calling series.setFormat({fill:"#008050"}). The handle targets the same series across worksheet filters. After replacing the source, rediscover series. Explicit point colors and negative-value overrides are retained. For supported column charts getFormat reads effective category label rotation in degrees; automatic label intervals and numeric axis settings are null. A hidden legend has null position. Mixed value-label visibility yields null. series.getFormat returns effective #RRGGBB for automatic, RGB and theme fills, plus the theme key when present; none and other fills have null color. series.getPoints lists plotted numeric points under current chart visibility settings. Each point carries its original zero-based sourceIndex; use its setFormat({fill:"#FF8800"}) to recolor that point. Match series and category names explicitly and disambiguate repeats. Rediscover points after rebinding chart data.

```typescript
type ExcelColumnChartType = "columnClustered" | "columnStacked";
interface ExcelChartFormat {categoryAxis:{labelRotation:number; labelInterval:number|null}; valueAxis:{minimum:number|null; maximum:number|null; majorUnit:number|null}; legend:{visible:boolean; position:"left"|"right"|"top"|"bottom"|"topRight"|null}; dataLabels:{showValue:boolean|null};}
interface ExcelSeriesFormat {fill:string|null; fillSource:"automatic"|"rgb"|"theme"|"none"|"other"; theme:string|null;}
interface ExcelChartPoint {readonly sourceIndex:number; readonly category:string; readonly value:number; setFormat(format:{fill:string}):void;}
interface ExcelChartSeries {readonly index: number; readonly name: string; readonly hasValueSource: boolean; readonly categories: readonly string[]; readonly values: readonly (number | null)[];}
interface ExcelChartSeriesHandle {readonly id: string; readonly name: string; getFormat(): ExcelSeriesFormat; setFormat(format: {fill:string}): void; getPoints(): ExcelChartPoint[];}
interface ExcelChartPlacement {from: string; to: string;}
interface ExcelChartUpdate {categoryAxis?: {labelRotation?: number; labelInterval?: number | null}; valueAxis?: {minimum?: number | null; maximum?: number | null; majorUnit?: number | null}; legend?: {visible?: boolean; position?: "left"|"right"|"top"|"bottom"|"topRight"}; dataLabels?: {showValue: boolean}; title?: string; type?: ExcelColumnChartType; placement?: ExcelChartPlacement;}
interface ExcelChartOptions extends ExcelChartUpdate {type: ExcelColumnChartType; source: ExcelRange;}
interface ExcelChart {
  getFormat(): ExcelChartFormat;
  getSeries(): ExcelChartSeriesHandle[];
  readData(): ExcelChartSeries[];
  readonly id: string; readonly title: string; readonly type: ExcelColumnChartType | "other";
  readonly source: Readonly<{worksheetName: string; address: string}> | null;
  readonly placement: Readonly<ExcelChartPlacement> | null;
  setSource(range: ExcelRange): void; update(options: ExcelChartUpdate): void;
}
```

```js
await office.excel.run(book => {
  const detail = book.getWorksheet('Releases').getTable('ReleaseLog');
  const matrix = detail.visibleRows().crossTab({rows:'Module', columns:'Status'});
  if (matrix.length < 2) return;
  const summary = book.addWorksheet('Release totals');
  summary.writeMatrix('A1', matrix);
  book.sync();
  const source = summary.getUsedRange({contentsOnly:true});
  if (!source) return;
  book.getWorksheet('Overview').addChart({type:'columnClustered', title:'Module releases', source,
    legend:{position:'bottom'}, dataLabels:{showValue:true}});
  book.sync();
});
```
