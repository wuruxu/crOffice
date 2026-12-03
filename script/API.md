# crOffice JavaScript SDK 1.10

## runtime (shared)

Scripts receive office as their only SDK entry point. Use one awaited run callback. Writes queue until sync(); reads see the last sync. Changes publish only after a successful script and a document-version check. Run undo, redo, or paragraph insertion as the only edit. Only the entry point for the open document exists. replaceAll counts literal matches before occurrence filtering, numbering from one across paragraphs in document order. wholeWord uses Unicode word boundaries. Read matched, replaced and optional Word pageNumber after sync. Results describe the private snapshot until the editor commits.

```typescript
type ReplaceOptions = {occurrence?: "all" | "first" | "even" | "odd"; wholeWord?: boolean};
interface ReplacementResult {readonly matched: number; readonly replaced: number; readonly pageNumber?: number;}
type OfficeCommand = "undo" | "redo" | "bold" | "italic" | "strike";
interface OfficeCommands {
  getState(names: OfficeCommand[]): Partial<Record<OfficeCommand, {enabled: boolean; checked?: boolean | null}>>;
  execute(name: OfficeCommand): void;
}
interface OfficeEntry<T> { run(callback: (document: T) => void | Promise<void>): Promise<void>; }
declare const office: {readonly word?: OfficeEntry<WordDocument>; readonly excel?: OfficeEntry<ExcelWorkbook>; readonly slides?: OfficeEntry<SlidePresentation>; readonly commands: OfficeCommands};
```

```js
const api = office.word ?? office.excel ?? office.slides; await api.run(doc => { doc.sync(); });
```

## document (docx)

getCurrentParagraph and getCurrentLine return null without a captured caret. getCurrentLine uses the captured visual line. createDraft opens a new Word tab and must be the only edit; it accepts the same paragraphs as insertParagraphs. getTitleParagraph uses the native title resolver and returns null for an unresolved target. getHeadings uses the effective Word outline level (1–9); omit the level for all headings. Current page and selection refer to the captured document. Search uses case-sensitive literals. For a literal page replacement, call doc.getCurrentPage().replaceAll(needle, replacement) once; inserted text is never searched again by that call. Refresh ranges after changing text. To add a table, call doc.insertTable(3, 8) then doc.sync() for three rows and eight columns. To fill the first row of a new table, pass {headerFill: '#RRGGBB'} as the third argument. Other rows keep their default background. It inserts after the captured editable body paragraph and preserves its text. A document containing a single empty body paragraph also accepts insertion without a caret. In other documents place the caret in the body first. A TOC update needs an existing editable TOC. It uses the final pagination of the script edits, including paragraph styles. Pages updates only the page fields. Chapter handles identify headings within one script, even if titles repeat. Look up both headings, using level and document order to disambiguate duplicates. moveBefore requires siblings under the same parent and preserves nested headings and body content. Refresh the chapter listing after changes to read current titles and order. Chapter searches include the heading, table paragraphs and nested chapters. Pass {includeSubchapters:false} to stop at the first child heading. getComments returns root threads, optionally filtered by resolution; anchors use paragraph handles, snapshot paragraph ids and UTF-16 offsets, or null if unavailable. Replies retain their depth. Call setResolved only when canResolve is true, then sync and query again.

```typescript
interface WordSearch { findAll(needle: string): WordRange[]; replaceAll(needle: string, replacement: string, options?: ReplaceOptions): ReplacementResult; }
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
  findAll(needle: string, options?: ChapterScope): WordRange[];
  replaceAll(needle: string, replacement: string, options?: ChapterScope & ReplaceOptions): ReplacementResult;
}
interface CommentPoint {readonly paragraphId: number; readonly paragraph: WordParagraph; readonly offset: number;}
interface WordCommentThread {
  readonly id: string; readonly author: string; readonly text: string; readonly resolved: boolean; readonly canResolve: boolean;
  readonly anchor: {start: CommentPoint; end: CommentPoint} | null;
  readonly replies: readonly {author: string; text: string; depth: number}[];
  setResolved(value: boolean): void;
}
interface WordDocument {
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

Ranges refer to UTF-16 offsets inside one paragraph. Mixed font values read as null. Font size is in points. Use hex RGB for color. A text assignment is single-line. insertParagraphs replaces the range and must be the only edit; use at most 256 paragraphs and 65,536 UTF-16 units. Role defaults to body for strings. insertTableAfter takes rows, columns and optional {headerFill: '#RRGGBB'} to fill the first row. styleId is the document style identifier (empty if none is resolved). outlineLevel is the effective heading level from 1 to 9, or null for body text.

```typescript
interface WordFontFormat {
  bold?: boolean; italic?: boolean; strike?: boolean; underline?: string;
  name?: string; size?: number; color?: string; highlight?: string | null;
}
interface WordFont {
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
interface WordRange extends WordSearch {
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

Section indices are zero-based. Page setup dimensions and margins use points. Header/footer kinds are default, first and even. makeIndependent separates an inherited story. setText sets the entire header or footer for this section and kind; replacing rich content or enabling even stories requires confirmation. Cell coordinates within Word tables are zero-based. insertTable returns a handle immediately. writeMatrix takes rectangular single-line strings and replaces cell text, leaving additional paragraphs empty. Address a merged cell only once per matrix. Row formatting applies once per logical cell. Call sync before reading paragraphs of newly inserted cells. Example: await office.word.run(doc => { const t = doc.insertTable(8, 3); t.writeMatrix(0, 0, [["Name", "Team", "Date"]]); t.getRow(0).setFormat({fill:"#4B5320",font:{bold:true,color:"#FFFFFF"}}); doc.sync(); });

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
interface WordTable {
  readonly rowCount: number; readonly columnCount: number;
  getCell(row: number, column: number): WordCell | null;
  getRow(row: number): {setFormat(format: WordCellFormat): void};
  writeMatrix(row: number, column: number, values: string[][]): void;
}
```

```js
await office.word.run(doc => { doc.sections[0].getHeader('first').replaceAll('Draft', 'Final'); doc.sync(); });
```

## worksheets (xlsx)

getSelectedRange returns the captured contiguous selection on the active worksheet, or null. getUsedRange returns a bounding rectangle of stored content, formulas or explicitly styled cells, or null on an empty sheet. Coordinates use A1 notation. A used rectangle can exceed the per-operation limit: read it in chunks. Pass {contentsOnly:true} to exclude style-only cells. addWorksheet(name) returns a handle immediately and becomes discoverable after sync. The workbook validates names case-insensitively, including hidden sheets. All sheet creations and writes in one script publish together and undo together. writeMatrix starts at one A1 cell, sizes the destination to the nonempty rectangular array and writes literal values (including strings starting with =); up to 65536 cells per call. getSelectedRanges returns every captured area, or an empty list. getWorksheets lists visible tabs; getHiddenWorksheets lists ordinarily hidden tabs. moveTo uses a one-based visible tab position. Saved handles retain their sheet identity after rename and moves. Changes are observable after sync. For example, for (const r of book.getSelectedRanges()) r.setFormat({numberFormat:"0.00%"}). To resize columns B through D use sheet.getRange("B1:D1").setColumnWidth(18). getPivotTables lists the report name and result range at discovery. refresh recalculates that report from its supported workbook source, including earlier queued edits. Retrieve the list again after refreshing to read new result bounds. getNamedRange uses worksheet-local names before workbook names. It returns the actual target range (worksheetName and address), or null for unavailable names, expressions, hidden targets or nonrectangular references. Queue worksheet or workbook recalculate after input changes, then sync before reading supported formula results. Worksheet recalculation uses worksheet scope; use workbook recalculation for cross-sheet dependencies.

```typescript
interface ExcelWorkbook {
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
interface ExcelPivotTable {readonly name: string; readonly address: string; refresh(): void;}
interface ExcelWorksheet {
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

Range reads/writes and formatting support up to 65,536 cells per call. Use matching rectangular matrices. Formulas start with =. The format patch sets absolute values; color and fill take #RRGGBB. A protected or merged non-anchor cell can reject the complete edit. numberFormat accepts Excel format codes, e.g. 0.00%. summarize visits stored cells without the matrix size limit; it includes numeric formula results, skips nonnumeric values and fails for unavailable formula results. Empty numeric sets have count and sum zero, other metrics null. Defaults to sum, average and count. getFormat reads base cell formatting; mixed fields or absent colors are null. Conditional and table overlays are excluded. fillFormula uses the top-left as the formula origin; relative references shift in both axes. copyFrom snapshots an equally sized source (including overlap); values copy typed results and clear corresponding blanks, formulas copy only formula cells and translate references, formats copy the base cell style. Errors/unavailable results cannot be pasted as values. findAll returns row-major A1 addresses (default first 1000; limit up to 65536). Search and replacement affect text constants only. Matching is case-sensitive, whole-cell by default; wholeCell:false matches literal substrings. matched/replaced count cells after sync. rowCount counts populated rows within the supplied range, including a header if selected. Font size is in points (1–409). visibleOnly().summarize() excludes manually hidden rows, filtered-out rows and hidden columns. clearContents({kind:"constants"}) clears stored constants, including text, numbers and booleans, and retains formulas and formatting. setRowHeight affects every intersecting row in points (0 < height <= 409.5); setColumnWidth affects intersecting columns in Excel character-width units (0 < width <= 255). A single sizing request covers at most 65,536 tracks.

```typescript
type SummaryMetric = "rowCount" | "count" | "sum" | "average" | "min" | "max";
type ExcelValue = number | string | boolean | null;
interface ExcelFormat {bold?: boolean; italic?: boolean; name?: string; size?: number; underline?: "none"|"single"|"double"|"singleAccounting"|"doubleAccounting"; color?: string; fill?: string; numberFormat?: string; horizontalAlignment?: "general"|"left"|"center"|"right"|"fill"|"justify"|"distributed"|"centerContinuous"; verticalAlignment?: "top"|"center"|"bottom"|"justify"|"distributed"; wrapText?: boolean;}
interface ExcelRange {
  readonly worksheetName: string;
  readonly address: string;
  setRowHeight(points: number): void;
  setColumnWidth(characters: number): void;
  visibleOnly(): {summarize(metrics?: SummaryMetric[]): ExcelMetrics};
  clearContents(options?: {kind?: "constants"}): void;
  selectColumns(names: readonly string[]): ExcelProjection;
  read(options?: {fields?: ("values" | "formulas" | "text")[]}): {values?: ExcelValue[][]; formulas?: (string | null)[][]; text?: string[][]};
  setValues(matrix: ExcelValue[][]): void;
  setFormulas(matrix: string[][]): void;
  setFormat(patch: ExcelFormat): void;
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

getSelectedSlide returns the slide captured at invocation, with a one-based number. getTextShapes returns slide-local text shapes in document order. Shape ids are snapshot-local. Text joins paragraphs with newlines; replacements stay within individual paragraphs. Matching read-only text rejects the transaction. Use slide.replaceAll for all local text shapes or shape.replaceAll for one shape. getSlides includes hidden slides in deck order. Slide positions and moveTo are one-based; handles retain slide identity after sync. Selected shape refers to the shape selected when the command opened. Applying fill requires a fillable shape. alignToSlide aligns the captured movable shape to the slide using its transformed bounds. Specify at least one axis; vertical center is middle. getShapes enumerates placed slide-local objects. Inspect name, type, text and transformed bounds in slide DIPs to distinguish duplicate names; canFill and canAlign describe supported operations. Re-enumerate after sync for current geometry. Shape ids remain valid during this script.

```typescript
interface SlideTextShape {readonly id: number; readonly text: string; replaceAll(needle: string, replacement: string, options?: ReplaceOptions): ReplacementResult;}
interface SlideShapeActions {readonly id: number; setFill(color: string): void; alignToSlide(axes: {horizontal?: "left"|"center"|"right"; vertical?: "top"|"middle"|"bottom"}): void}
interface SlideShape extends SlideShapeActions {
  readonly name: string; readonly type: "shape" | "textBox" | "group" | "picture" | "connector" | "table" | "chart" | "graphic";
  readonly text: string; readonly canFill: boolean; readonly canAlign: boolean;
  readonly bounds: {x: number; y: number; width: number; height: number};
}
interface PresentationSlide {readonly number: number; readonly name: string; readonly hidden: boolean; moveTo(position: number): void; setHidden(hidden: boolean): void; rename(name: string): void; getShapes(): SlideShape[]; getSelectedShape(): SlideShapeActions | null; getTextShapes(): SlideTextShape[]; replaceAll(needle: string, replacement: string, options?: ReplaceOptions): ReplacementResult;}
interface SlidePresentation {readonly commands: OfficeCommands; getSlides(): PresentationSlide[]; getSelectedSlide(): PresentationSlide; sync(): void;}
```

```js
await office.slides.run(deck => { const slide = deck.getSelectedSlide(); slide.replaceAll('Old product', 'New product'); deck.sync(); });
```

## rows (xlsx)

For a formal table use getTables(), getColumn(name), where or groupBy. getDataRange/getColumn omit header and totals, returning null when empty. For ordinary ranges the first row supplies headers. getColumnByHeader accepts an optional absolute worksheet headerRow. Names ignore case, unknown or duplicate names throw. Queries stream populated data rows (including hidden rows), omit entirely blank rows and do not change the sheet filter. Conditions combine with AND, compare typed scalars without conversion; contains is a literal text test. Numeric metrics skip nonnumbers. rowCount counts matching records including blank amounts; count counts numeric amounts. Query results may be written with setValues. After queued edits, sync before reading. Use selectColumns(names) on a table, header range or filtered rows. readPage returns rows in source order, with one-based worksheet rowNumber and typed values in requested order. Pass nextCursor unchanged to the same projection until null; keep source data unchanged while paging. Page capacity is at most 65536 returned cells. Results may be shorter for large text payloads. Append up to 65,536 cells using formal column names. Omit calculated columns. Set filters with a nonempty list of display strings, including an empty string for blanks. Sorting uses visible data rows and preserves the totals row. Sort keys are in priority order. visibleRows excludes filtered-out and manually hidden rows, retains requested columns and original worksheet row numbers, and composes with where, selectColumns, summarize and groupBy. getFilters returns saved criteria by column; kind and attributes use SpreadsheetML names. For a plain value list (canExtendValues), union its values with the new values before calling setFilterValues; the empty string includes blanks. getSort returns null if absent, else keys in priority order. Only when canExtend is true, map each key to {column,order} and append a new value key on a different column. Use reapplySort for saved complex rules. updateRowsByKey takes one nonblank typed key per record, and literal values for the columns to update. Text keys preserve case and leading zeros. All records must match, the key column must be populated and unique throughout the data rows, and calculated columns cannot be overwritten. Hidden rows are included. After sync, matched and modified count records and changed rows, respectively.

```typescript
interface ExcelProjection {readPage(options?: {limit?: number; cursor?: number | null}): {rows: {rowNumber: number; values: ExcelValue[]}[]; nextCursor: number | null};}
type ExcelMetrics = Partial<Record<SummaryMetric, number | null>>;
type ExcelGroup = ExcelMetrics & {key: ExcelValue};
interface ExcelCondition {column: string; op?: "eq"|"ne"|"lt"|"lte"|"gt"|"gte"|"contains"; value: ExcelValue;}
interface ExcelRows {selectColumns(names: readonly string[]): ExcelProjection; where(condition: ExcelCondition): ExcelRows; summarize(column: string, metrics?: SummaryMetric[]): ExcelMetrics; groupBy(key: string, column: string, metrics?: SummaryMetric[]): ExcelGroup[];}
interface ExcelFilterRule {column: string; kind: string; values: string[]; canExtendValues: boolean; attributes: Record<string,string>; details: {kind: string; attributes: Record<string,string>}[];}
interface ExcelSortState {keys: {column: string | null; order: "ascending" | "descending"; by: string; attributes: Record<string,string>}[]; attributes: Record<string,string>; canExtend: boolean;}
interface ExcelTable {
  visibleRows(): ExcelRows;
  getFilters(): ExcelFilterRule[];
  getSort(): ExcelSortState | null;
  appendRows(records: ReadonlyArray<Readonly<Record<string, ExcelValue>>>): void;
  updateRowsByKey(keyColumn: string, records: ReadonlyArray<Readonly<Record<string, ExcelValue>>>): {readonly matched: number; readonly modified: number};
  setFilterValues(column: string, values: readonly string[]): void;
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
