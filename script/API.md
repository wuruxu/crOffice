# crOffice JavaScript SDK 1.3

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

getCurrentParagraph and getCurrentLine return null without a captured caret. getCurrentLine uses the captured visual line. createDraft opens a new Word tab and must be the only edit; it accepts the same paragraphs as insertParagraphs. getTitleParagraph uses the native title resolver and returns null for an unresolved target. getHeadings uses the effective Word outline level (1–9); omit the level for all headings. Current page and selection refer to the captured document. Search uses case-sensitive literals. For a literal page replacement, call doc.getCurrentPage().replaceAll(needle, replacement) once; inserted text is never searched again by that call. Refresh ranges after changing text.

```typescript
interface WordSearch { findAll(needle: string): WordRange[]; replaceAll(needle: string, replacement: string, options?: ReplaceOptions): ReplacementResult; }
interface WordPage extends WordSearch { readonly number: number; readonly sectionIndex: number; getRanges(): WordRange[]; }
interface WordBody extends WordSearch {
  getParagraphs(): WordParagraph[];
  readParagraphs(options?: {fields?: ("text" | "editable" | "alignment" | "paragraphFormat")[]; offset?: number; limit?: number}): Partial<Pick<WordParagraph,"text"|"editable"|"alignment"|"paragraphFormat">>[];
  getTables(): WordTable[];
}
interface WordDocument {
  readonly body: WordBody;
  readonly sections: readonly WordSection[];
  readonly commands: OfficeCommands;
  createDraft(paragraphs: DraftParagraph[]): void;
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

Ranges refer to UTF-16 offsets inside one paragraph. Mixed font values read as null. Font size is in points. Use hex RGB for color. A text assignment is single-line. insertParagraphs replaces the range and must be the only edit; use at most 256 paragraphs and 65,536 UTF-16 units. Role defaults to body for strings. insertTableAfter takes rows then columns.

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
  insertTableAfter(rows: number, columns: number): void;
}
interface WordParagraphFormat {
  leftIndent?: number; rightIndent?: number; leftIndentCharacters?: number; rightIndentCharacters?: number;
  firstLineIndent?: number; hangingIndent?: number; spaceBefore?: number; spaceAfter?: number;
  lineSpacing?: number; lineSpacingPoints?: number; contextualSpacing?: boolean; keepWithNext?: boolean; pageBreakBefore?: boolean;
}
interface WordParagraph {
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

Section indices are zero-based. Page setup dimensions and margins use points. Header/footer kinds are default, first and even. makeIndependent separates an inherited story. setText sets the entire header or footer for this section and kind; replacing rich content or enabling even stories requires confirmation. Cell coordinates within Word tables are zero-based.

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
interface WordTable {
  readonly rowCount: number; readonly columnCount: number;
  getCell(row: number, column: number): {getParagraphs(): WordParagraph[]} | null;
}
```

```js
await office.word.run(doc => { doc.sections[0].getHeader('first').replaceAll('Draft', 'Final'); doc.sync(); });
```

## worksheets (xlsx)

getSelectedRange returns the captured contiguous selection on the active worksheet, or null. getUsedRange returns a bounding rectangle of stored content, formulas or explicitly styled cells, or null on an empty sheet. Coordinates use A1 notation. A used rectangle can exceed the per-operation limit: read it in chunks.

```typescript
interface ExcelWorkbook {
  readonly commands: OfficeCommands;
  getWorksheets(): ExcelWorksheet[];
  getWorksheet(name: string): ExcelWorksheet;
  getActiveWorksheet(): ExcelWorksheet;
  getSelectedRange(): ExcelRange | null;
  sync(): void;
}
interface ExcelWorksheet {
  readonly name: string;
  getUsedRange(): ExcelRange | null;
  getTables(): ExcelTable[];
  getRange(address: string): ExcelRange;
}
```

```js
await office.excel.run(book => { const sheet = book.getActiveWorksheet(); sheet.getRange('C6').setFormulas([['=SUM(C1:C5)']]); book.sync(); });
```

## cells (xlsx)

Range reads/writes and formatting support up to 65,536 cells per call. Use matching rectangular matrices. Formulas start with =. The format patch sets absolute values; color and fill take #RRGGBB. A protected or merged non-anchor cell can reject the complete edit. numberFormat accepts Excel format codes, e.g. 0.00%. summarize visits stored cells without the matrix size limit; it includes numeric formula results, skips nonnumeric values and fails for unavailable formula results. Empty numeric sets have count and sum zero, other metrics null. Defaults to sum, average and count. getFormat reads base cell formatting; mixed fields or absent colors are null. Conditional and table overlays are excluded. fillFormula uses the top-left as the formula origin; relative references shift in both axes. copyFrom snapshots an equally sized source (including overlap); values copy typed results and clear corresponding blanks, formulas copy only formula cells and translate references, formats copy the base cell style. Errors/unavailable results cannot be pasted as values. findAll returns row-major A1 addresses (default first 1000; limit up to 65536). Search and replacement affect text constants only. Matching is case-sensitive, whole-cell by default; wholeCell:false matches literal substrings. matched/replaced count cells after sync. rowCount counts populated rows within the supplied range, including a header if selected. Font size is in points (1–409).

```typescript
type SummaryMetric = "rowCount" | "count" | "sum" | "average" | "min" | "max";
type ExcelValue = number | string | boolean | null;
interface ExcelFormat {bold?: boolean; italic?: boolean; name?: string; size?: number; underline?: "none"|"single"|"double"|"singleAccounting"|"doubleAccounting"; color?: string; fill?: string; numberFormat?: string; horizontalAlignment?: "general"|"left"|"center"|"right"|"fill"|"justify"|"distributed"|"centerContinuous"; verticalAlignment?: "top"|"center"|"bottom"|"justify"|"distributed"; wrapText?: boolean;}
interface ExcelRange {
  readonly address: string;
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

getSelectedSlide returns the slide captured at invocation, with a one-based number. getTextShapes returns slide-local text shapes in document order. Shape ids are snapshot-local. Text joins paragraphs with newlines; replacements stay within individual paragraphs. Matching read-only text rejects the transaction. Use slide.replaceAll for all local text shapes or shape.replaceAll for one shape.

```typescript
interface SlideTextShape {readonly id: number; readonly text: string; replaceAll(needle: string, replacement: string, options?: ReplaceOptions): ReplacementResult;}
interface PresentationSlide {readonly number: number; getTextShapes(): SlideTextShape[]; replaceAll(needle: string, replacement: string, options?: ReplaceOptions): ReplacementResult;}
interface SlidePresentation {readonly commands: OfficeCommands; getSelectedSlide(): PresentationSlide; sync(): void;}
```

```js
await office.slides.run(deck => { const slide = deck.getSelectedSlide(); slide.replaceAll('Old product', 'New product'); deck.sync(); });
```

## rows (xlsx)

For a formal table use getTables(), getColumn(name), where or groupBy. getDataRange/getColumn omit header and totals, returning null when empty. For ordinary ranges the first row supplies headers. getColumnByHeader accepts an optional absolute worksheet headerRow. Names ignore case, unknown or duplicate names throw. Queries stream populated data rows (including hidden rows), omit entirely blank rows and do not change the sheet filter. Conditions combine with AND, compare typed scalars without conversion; contains is a literal text test. Numeric metrics skip nonnumbers. rowCount counts matching records including blank amounts; count counts numeric amounts. Query results may be written with setValues. After queued edits, sync before reading.

```typescript
type ExcelMetrics = Partial<Record<SummaryMetric, number | null>>;
type ExcelGroup = ExcelMetrics & {key: ExcelValue};
interface ExcelCondition {column: string; op?: "eq"|"ne"|"lt"|"lte"|"gt"|"gte"|"contains"; value: ExcelValue;}
interface ExcelRows {where(condition: ExcelCondition): ExcelRows; summarize(column: string, metrics?: SummaryMetric[]): ExcelMetrics; groupBy(key: string, column: string, metrics?: SummaryMetric[]): ExcelGroup[];}
interface ExcelTable {readonly columnNames: readonly string[]; readonly name: string; readonly address: string; getDataRange(): ExcelRange | null; summarize(column: string, metrics?: SummaryMetric[]): ExcelMetrics; getColumn(name: string): ExcelRange | null; where(condition: ExcelCondition): ExcelRows; groupBy(key: string, column: string, metrics?: SummaryMetric[]): ExcelGroup[];}
```

```js
await office.excel.run(book => { const table = book.getActiveWorksheet().getTables()[0]; if (!table) throw Error('Select a worksheet with a table.'); const groups = table.where({column:'Status',value:'Paid'}).groupBy('Department','Amount',['sum','rowCount']); book.sync(); });
```
