# crOffice JavaScript SDK 1.65

## runtime (shared)

Scripts receive office as their only SDK entry point. Use one awaited run callback. Writes queue until sync(); reads see the last sync. Changes publish only after a successful script and a document-version check. Run undo, redo, or paragraph insertion as the only edit. Only the entry point for the open document exists. replaceAll counts literal matches before occurrence filtering, numbering from one across paragraphs in document order. wholeWord uses Unicode word boundaries. Read matched, replaced and optional Word pageNumber after sync. Results describe the private snapshot until the editor commits. Call office.report({text}) inside run to return a read-only answer in chat. The final report (1–65536 UTF-16 code units) is published only after the script and any edits succeed. A report alone leaves undo history untouched. When the user selects an @ document, office.reference.info describes the send-time snapshot. Inside the active run use reference.read({worksheet,range}) for up to 1024 cells, or read({slide,offset,character,limit}) for text (one-based slide, zero-based paragraph offset). Continue with nextOffset and nextCharacter. Referenced data is read-only. See the reference group for outline discovery, text search, typed Excel data and table queries.

```typescript
type ReplaceOptions = {occurrence?: "all" | "first" | "even" | "odd"; wholeWord?: boolean};
interface ReplacementResult {readonly matched: number; readonly replaced: number; readonly pageNumber?: number;}
type OfficeCommand = "undo" | "redo" | "bold" | "italic" | "strike";
interface OfficeCommands {
  getState(names: OfficeCommand[]): Partial<Record<OfficeCommand, {enabled: boolean; checked?: boolean | null}>>;
  execute(name: OfficeCommand): void;
}
interface OfficeEntry<T> { run(callback: (document: T) => void | Promise<void>): Promise<void>; }
interface OfficeDocumentReference {readonly info: {name:string; format:string; worksheets?:string[]; slideCount?:number; paragraphCount?:number; chartCount?:number}; read(options?:{worksheet?:string; range?:string; slide?:number; offset?:number; character?:number; limit?:number}): {cells?:{address:string;text:string;formula?:string}[]; paragraphs?:{index:number;text:string;title?:boolean;table?:number;row?:number;column?:number}[]; nextOffset?:number; nextCharacter?:number; worksheets?:string[]};}
declare const office: {readonly reference?: OfficeDocumentReference; report(result: {text: string}): void; readonly word?: OfficeEntry<WordDocument>; readonly excel?: OfficeEntry<ExcelWorkbook>; readonly slides?: OfficeEntry<SlidePresentation>; readonly commands: OfficeCommands};
interface ChartLegendEntry {readonly index:number; readonly name:string; setTextFormat(format:{bold?:boolean; color?:string}):void;}
interface ExcelChartPoint {readonly sourceIndex:number; readonly category:string; readonly value:number; setFormat(format:ChartFillFormat):void; getFormat():ChartPointFormat; getExplosion():number; setExplosion(percent:number):void; setDataLabel(options:ChartDataLabelOptions):void;}
interface ChartPointFormat {fill:string|null; alpha:number|null; fillSource:"point"|"series"|"automatic";}
interface ChartDataLabelOptions {showValue?:boolean; showPercentage?:boolean; showCategoryName?:boolean; separator?:string; numberFormat?:string; position?:"center"|"insideEnd"|"insideBase"|"outsideEnd"|"bestFit"|"left"|"right"|"top"|"bottom";}
type ChartFillFormat = {fill:string; alpha?:number} | {fill?:string; alpha:number};
```

```js
const api = office.word ?? office.excel ?? office.slides; await api.run(doc => { doc.sync(); });
```

## reference (shared)

All methods read the same send-time snapshot inside the active document run. chartCount counts native charts in the captured body, visible worksheets, or slides. getCharts lists paged snapshot-local ids, titles, types and locations. Use readChart({id,series,offset,limit}) after choosing by title/location; one-based chart numbers remain accepted. Series are one-based and point offsets zero-based; missing values are null. Labels are previews of up to 256 UTF-16 units. Call getOutline first to discover source names and positions. level filters Word headings (1–9). readSection takes a heading index from getOutline and includes that heading, nested headings, paragraphs and table cell coordinates up to the next heading of equal or higher rank. Reuse nextCursor with the same heading to continue, including within long paragraphs. Excel usedRange covers cell contents and spills; table range includes headers and totals, dataRange excludes both. findText returns non-overlapping occurrences and short context in body paragraphs, slide text or visible worksheets’ display text. Offsets are UTF-16, paragraph indices zero-based, slide numbers one-based. Exact case is the default; caseSensitive:false uses locale-aware comparison. Keep options unchanged when passing nextCursor as cursor; stop only when nextCursor is null, even if a search page has no hits. getOutline returns up to 256 entries per page; findText up to 100 hits. readRange returns every cell in row-major order (up to 1024), with type, underlying scalar, display text and optional formula. Excel numeric dates use serial values, empty cells are blank/null, known errors carry their code, unavailable formula results are null. readTable and the table form of groupBy accept formal tables on visible worksheets; names are case-insensitive. Data rows exclude headers and totals, include filtered/hidden rows and omit completely blank rows. readTable preserves requested column order and returns at most 1024 values per page. groupBy can also query an ordinary range using worksheet, range and optional absolute headerRow (defaults to its first row). Data begins below the header and extends through the last row of the range. Each requested name must identify exactly one nonempty text header. groupBy runs across the source, defaults to sum and rowCount, and uses native Excel metrics: count counts numeric values, rowCount counts populated rows. Unavailable values in a requested query column raise an error. Word getTables returns snapshot-local ids, the first paragraph index, the nearest preceding heading if any, and grid dimensions. Supply headingIndex to include tables in that heading and its subheadings. readTableMatrix uses zero-based row/column positions. The anchor holds the cell's paragraphs and full merge spans; covered and omitted positions are null. Read successive row pages with nextCursor. For wide tables use startColumn and columnCount; each page holds up to 1024 positions and 65536 UTF-16 units including paragraph boundaries. Excel queryRows and crossTab accept the same two sources as groupBy. Up to 32 conditions are ANDed, and op defaults to eq. queryRows returns original one-based worksheet row numbers and values in projection order. crossTab returns a matrix ready for writeMatrix: set rows and columns to header names, then choose rowCount (default) or sum with a value column. The dynamic tool returns the matrix in its matrix field. For an @-referenced XLSX, getTable(name) creates a read-only comparison handle. Use the formal table name from the reference outline. Name and column resolution take place when compareByKey reads the reference snapshot.

```typescript
type ReferenceOutlineEntry = {kind:'heading'; level:number; text:string; index:number} | {kind:'slide'; slide:number; title:string} | {kind:'worksheet'; worksheet:string; usedRange:string|null} | {kind:'table'; worksheet:string; name:string; range:string; dataRange:string|null; columns:string[]};
type ReferenceTextHit = {text:string; context:string; start:number; end:number} & ({index:number; slide?:number} | {worksheet:string; address:string});
type ReferenceCell = {address:string; text:string; formula?:string} & ({type:'number'; value:number} | {type:'string'|'error'; value:string} | {type:'boolean'; value:boolean} | {type:'blank'|'unavailable'; value:null});
type ReferenceExcelSource = {table:string; worksheet?:never; range?:never; headerRow?:never} | {worksheet:string; range:string; headerRow?:number; table?:never};
type ReferenceWordTable = {id:string; index:number; rowCount:number; columnCount:number; headingIndex?:number; heading?:string};
type ReferenceWordCell = {paragraphs:string[]; rowSpan:number; columnSpan:number};
interface ReferenceExcelTable {readonly name:string;}
interface OfficeDocumentReference {
  getOutline(options?:{level?:number; cursor?:string|null; limit?:number}): {entries:ReferenceOutlineEntry[]; nextCursor:string|null};
  findText(text:string, options?:{caseSensitive?:boolean; worksheet?:string; slide?:number; limit?:number; cursor?:string|null}): {matches:ReferenceTextHit[]; nextCursor:string|null};
  getCharts(options?:{limit?:number; cursor?:string|null}): {charts:({id:string; title:string; type:string} & ({index:number} | {worksheet:string; anchor?:string} | {slide:number; shape:number}))[]; nextCursor:string|null};
  readSection(options:{headingIndex:number; cursor?:string|null; limit?:number}): {paragraphs:{index:number; text:string; level?:number; table?:number; row?:number; column?:number}[]; nextCursor:string|null};
  readChart(options:({id:string; chart?:never}|{chart:number; id?:never}) & {series?:number; offset?:number; limit?:number}): {chart:number; title:string; series:number; seriesCount:number; seriesName:string; pointCount:number; points:{index:number; category:string|null; value:number|null}[]; nextOffset?:number};
  readRange(options:{worksheet:string; range:string}): {worksheet:string; range:string; cells:ReferenceCell[]};
  getTable(name:string): ReferenceExcelTable;
  readTable(options:{table:string; columns?:readonly string[]; limit?:number; cursor?:string|null}): {columns:string[]; rows:{rowNumber:number; values:ExcelValue[]}[]; nextCursor:string|null};
  groupBy(options:ReferenceExcelSource & {by:string; column:string; metrics?:readonly SummaryMetric[]}): {groups:ExcelGroup[]};
  getTables(options?:{headingIndex?:number; cursor?:string|null; limit?:number}): {tables:ReferenceWordTable[]; nextCursor:string|null};
  readTableMatrix(options:{id:string; startColumn?:number; columnCount?:number; limit?:number; cursor?:string|null}): {startRow:number; startColumn:number; matrix:(ReferenceWordCell|null)[][]; nextCursor:string|null};
  queryRows(options:ReferenceExcelSource & {columns?:readonly string[]; conditions?:readonly ExcelCondition[]; limit?:number; cursor?:string|null}): {columns:string[]; rows:{rowNumber:number; values:ExcelValue[]}[]; nextCursor:string|null};
  crossTab(options:ReferenceExcelSource & ExcelCrossTabOptions & {conditions?:readonly ExcelCondition[]}): ExcelValue[][];
}
```

```js
await office.excel.run(book => {
  const ref = office.reference;
  if (!ref || ref.info.format !== 'xlsx') throw new Error('Mention the sales workbook.');
  const matrix = ref.crossTab({table:'Sales', rows:'Region', columns:'Quarter', metric:'sum', value:'Amount'});
  book.getActiveWorksheet().writeMatrix('A1', matrix);
  book.sync();
});
```

## document (docx)

getCurrentParagraph and getCurrentLine return null without a captured caret. getCurrentLine uses the captured visual line. createDraft opens a new Word tab and must be the only edit; it accepts the same paragraphs as insertParagraphs. getTitleParagraph uses the native title resolver and returns null for an unresolved target. getHeadings uses the effective Word outline level (1–9); omit the level for all headings. Current page and selection refer to the captured document. doc.body.findAll and doc.body.replaceAll search ordinary body paragraphs and body table cells in document order. Header and footer searches use their section story handles. Search uses case-sensitive literals by default. Pass {matchCase:false} to findAll or replaceAll for Unicode case folding. Returned ranges retain original UTF-16 offsets. Accents are significant. For a literal page replacement, call doc.getCurrentPage().replaceAll(needle, replacement) once; inserted text is never searched again by that call. Refresh ranges after changing text. To add a table, call doc.insertTable(3, 8) then doc.sync() for three rows and eight columns. To fill the first row of a new table, pass {headerFill: '#RRGGBB'} as the third argument. Other rows keep their default background. It inserts after the captured editable body paragraph and preserves its text. A document containing a single empty body paragraph also accepts insertion without a caret. In other documents place the caret in the body first. A TOC update needs an existing editable TOC. It uses the final pagination of the script edits, including paragraph styles. Pages updates only the page fields. Chapter handles identify headings within one script, even if titles repeat. Look up both headings, using level and document order to disambiguate duplicates. moveBefore requires siblings under the same parent and preserves nested headings and body content. Refresh the chapter listing after changes to read current titles and order. Chapter searches include the heading, table paragraphs and nested chapters. Pass {includeSubchapters:false} to stop at the first child heading. getComments returns root threads, optionally filtered by resolution; anchors use paragraph handles, snapshot paragraph ids and UTF-16 offsets, or null if unavailable. Scope filters use the captured page or selection intersecting the original text anchor, including point anchors. A caret matches comments at that position. Author matches the root author exactly. With canEdit, delete() removes a whole thread including replies and its markers, setText(text) replaces the root body as plain text, and setFormat({bold,color}) patches the supplied root text properties. With canReply, reply(text,{author}) appends a reply (default author crOffice). Delete an individual reply only when reply.canDelete. Reply IDs refer to the current document, newly queued replies have temporary IDs until the package is committed. Batch edits by calling doc.sync() after the loop, and query again for updated snapshots. Replies retain their depth. To change a root comment's author, call thread.setAuthor('admin') when canSetAuthor is true, then sync and query again. Replies retain their own authors. Call setResolved only when canResolve is true, then sync and query again. getBookmarks() lists named bookmarks with paired boundaries. getRanges() returns their nonempty paragraph ranges in current document order; a point bookmark returns an empty array. Ranges use the current text revision. Reacquire them after text edits. getFormFields() lists form controls bound by the engine in document order. Names preserve the available field name, title or tag and can be empty or repeated. Inspect canFill before setting a value. Checkboxes take booleans, dropdowns take an exact unique display label, editable combo boxes also accept custom text, and text/date inputs use native formatting and validation. Field descriptors reflect the latest sync at discovery; requery after writes, including changes to linked fields. getRevisions() returns recorded changes with a short source excerpt and a paragraph handle where the engine located the change, otherwise null. Review decisions target the captured revision type and ID. After sync, getRevisions omits reviewed handles. Paragraph text and layout are refreshed when the script commits. Read the resulting text in a new run. getCurrentTableRow returns the row of the captured caret in a body table, or null outside a table. The row follows insertions across sync within the same script. For targets explicitly chosen with #, doc.getMentionedObjects() returns typed handles in instruction order. doc.getMentionedObject() returns the first or null. A mentioned table is the entire Word table, including rows on other pages. Use target.table.getRow(0) to format its header, or target.chart.update() for a chart. getParagraphStyle(id) returns the effective definition including inherited properties and the immediate basedOn ID, including for unused styles. Unknown IDs return null. getCharacterStyles() lists existing named character styles by ID and display name, including unused definitions. Use their IDs with range.setCharacterStyle(id). Comment and reply formatRuns describe directly formatted bold or colored spans at UTF-16 offsets in the comment text. Read thread.getAnchorRanges() in document order; each range retains normal editor permissions. A point anchor yields an empty range and an unavailable anchor yields no ranges. Use reply.setText(text) when reply.canEdit. It replaces only the reply body as plain text and preserves its author and descendants. Use doc.getFootnotes() and doc.getEndnotes() for Word note stories. Each note has an ID and getParagraphs(); use paragraph.text and paragraph.canEdit before setText(string). Each write replaces one paragraph, preserving its reference mark. Complex or protected paragraphs, including linked captions, can be read. Query again after sync for updated text. doc.getStatistics({includeNotes:false}) reads the document captured at the start of the script, using the Word Count dialog rules. words counts words, characters excludes whitespace, and charactersWithSpaces includes spaces. Set includeNotes:true to include both footnotes and endnotes. Run a new command to count the committed result of an edit.

```typescript
interface WordParagraphStyle {readonly id: string; readonly name: string; readonly basedOn: string | null; readonly outlineLevel: number | null; readonly alignment: string; readonly font: Readonly<WordFont>; readonly paragraphFormat: WordParagraph["paragraphFormat"];}
type WordSearchOptions = {matchCase?: boolean; wholeWord?: boolean};
interface WordSearch { findAll(needle: string, options?: WordSearchOptions): WordRange[]; replaceAll(needle: string, replacement: string, options?: ReplaceOptions & WordSearchOptions): ReplacementResult; }
interface WordPage extends WordSearch { readonly number: number; readonly sectionIndex: number; getRanges(): WordRange[]; }
interface WordBody extends WordSearch {
  getParagraphs(): WordParagraph[];
  readParagraphs(options?: {fields?: ("text" | "editable" | "alignment" | "paragraphFormat" | "styleId" | "outlineLevel")[]; offset?: number; limit?: number}): Partial<Pick<WordParagraph,"text"|"editable"|"alignment"|"paragraphFormat" | "styleId" | "outlineLevel">>[];
  getTables(): WordTable[];
  getCharts(): WordChart[];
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
interface WordCommentFormatRun {readonly start:number; readonly end:number; readonly bold:boolean; readonly color:string|null;}
interface WordCommentReply {readonly id:string; readonly author:string; readonly text:string; readonly depth:number; readonly formatRuns:readonly WordCommentFormatRun[]; readonly canEdit:boolean; setText(text:string):void; readonly canDelete:boolean; delete():void;}
interface WordCommentHandle {
  readonly id:string; getAnchorRanges():WordRange[];
  delete():void; setText(text:string):void; setFormat(format:{bold?:boolean; color?:string}):void;
  reply(text:string, options?:{author?:string}):void;
  setAuthor(author: string): void;
}
interface WordCommentThread extends WordCommentHandle {
  readonly formatRuns: readonly WordCommentFormatRun[];
  readonly author: string; readonly text: string; readonly resolved: boolean; readonly canResolve: boolean; readonly canSetAuthor: boolean;
  readonly anchor: {start: CommentPoint; end: CommentPoint} | null;
  readonly canEdit:boolean; readonly canReply:boolean; readonly replies:readonly WordCommentReply[];
  setResolved(value: boolean): void;
}
interface WordBookmark {readonly name: string; getRanges(): WordRange[];}
interface WordFormField {readonly id: number; readonly name: string; readonly type: "checkbox"|"dropdown"|"comboBox"|"text"|"date"; readonly value: boolean|string; readonly choices: readonly string[]; readonly canFill: boolean; setValue(value: boolean|string): void;}
type WordRevisionKind = "insert"|"delete"|"runFormat"|"paragraphFormat"|"insertRow"|"deleteRow"|"insertCell"|"deleteCell"|"cellMerge"|"sectionFormat";
interface WordRevisionInfo {readonly id: string; readonly type: WordRevisionKind; readonly author: string; readonly excerpt: string; readonly paragraphId: number|null; readonly paragraph: WordParagraph|null; accept(): void; reject(): void;}
type WordObjectMention = {type:"table";table:WordTable}|{type:"chart";chart:WordChart};
interface WordNoteParagraph {readonly index:number; readonly text:string; readonly canEdit:boolean; setText(text:string):void;}
interface WordNote {readonly id:number; getParagraphs():WordNoteParagraph[];}
interface WordStatistics {readonly words:number; readonly characters:number; readonly charactersWithSpaces:number;}
interface WordDocument {
  getMentionedObjects(): WordObjectMention[]; getMentionedObject(): WordObjectMention | null;
  getIconSources(): {id:string; name:string; aliases?:string[]}[];
  getFormFields(): WordFormField[];
  getRevisions(): WordRevisionInfo[];
  getBookmarks(): WordBookmark[];
  getChapters(): WordChapter[];
  getStatistics(options?:{includeNotes?:boolean}):WordStatistics;
  getFootnotes():WordNote[]; getEndnotes():WordNote[];
  getComments(options?: {scope?: "document"|"page"|"selection"; author?: string; resolved?: boolean}): WordCommentThread[];
  getParagraphStyle(id: string): WordParagraphStyle | null;
  getCharacterStyles(): {readonly id:string; readonly name:string}[];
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

Ranges refer to UTF-16 offsets inside one paragraph. Mixed font values read as null. Font size is in points. Use hex RGB for color. A text assignment is single-line. insertParagraphs replaces the range and must be the only edit; use at most 256 paragraphs and 65,536 UTF-16 units. Role defaults to body for strings. insertTableAfter takes rows, columns and optional {headerFill: '#RRGGBB'} to fill the first row. styleId is the document style identifier (empty if none is resolved). outlineLevel is the effective heading level from 1 to 9, or null for body text. WordRange.getHyperlinks() reads linked text intersecting the range, including read-only paragraphs. Offsets are paragraph-relative UTF-16, start inclusive and end exclusive. Text is clipped to the intersection. Contiguous runs for the same link are grouped; a collapsed range returns no links. Setting baseline changes vertical placement and preserves the original characters. Mixed baseline values read as null. Use range.setHyperlink({bookmark:name}) to link nonempty editable text to an existing paired bookmark. It preserves direct formatting. Field text, text-only protected ranges and tracked documents are excluded. On a nonempty editable text range, setHyperlink({url}) creates or replaces an HTTP, HTTPS or mailto hyperlink, and clearHyperlink() removes the link on that range. Both preserve text and explicit run formatting; links on either side of a partial selection are preserved. The same field and tracking restrictions apply as for bookmark links. clearDirectFormatting() removes direct character formatting on a nonempty editable range. Text, hyperlinks, named character styles and paragraph formatting are preserved. Fields, text-only protected ranges and tracked documents are excluded. getFormatRuns() returns consecutive spans clipped to this range, in text order, with paragraph-relative UTF-16 offsets, text, effective font, explicit character style ID (empty for none), and an editable range handle. A caret returns no spans. Reacquire handles after text edits. Queue font or text changes on span.range. setCharacterStyle(id) applies an existing named character style to nonempty ordinary editable text and preserves direct formatting. The character style ID is staged on sync. Inherited font values from a style assignment are resolved when the script commits; inspect them in a new run. On ordinary text in an editable main-body paragraph with tracking off, range.addBookmark(name) creates a point bookmark at a caret or a bookmark spanning the selection. Use a unique name starting with a letter, followed by letters, digits or underscores (up to 40 UTF-16 units). The returned bookmark can be used after sync in this script: linkRange.setHyperlink({bookmark:mark.name}). Point bookmarks have no text ranges. addComment(text,options?) annotates a nonempty text range in one editable body or table-cell paragraph with Track Changes off. The optional author sets the comment author (default crOffice). Optional bold and #RRGGBB color apply to the comment text across all its lines. To style the selected document text use setFormat separately. addComment returns a script-local handle. Queue handle.reply(text) immediately; sync before reading handle.id, handle.getAnchorRanges() or the new thread through getComments(). Re-query in later scripts for the saved ID.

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
interface WordFormatRun {readonly start:number; readonly end:number; readonly text:string; readonly characterStyleId:string; readonly font:Readonly<WordFont>; readonly range:WordRange;}
interface WordRange extends WordSearch {
  addComment(text:string, options?:{author?:string; bold?:boolean; color?:string}): WordCommentHandle;
  addBookmark(name:string): WordBookmark;
  setHyperlink(target: {bookmark:string; url?:never}|{url:string; bookmark?:never}):void;
  getFormatRuns(): WordFormatRun[];
  setCharacterStyle(id:string):void;
  clearDirectFormatting(): void;
  clearHyperlink(): void;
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

Section indices are zero-based. Page setup dimensions and margins use points. Header/footer kinds are default, first and even. makeIndependent separates an inherited story. setText sets the entire header or footer for this section and kind; replacing rich content or enabling even stories requires confirmation. Cell coordinates within Word tables are zero-based. insertTable returns a handle immediately. writeMatrix takes rectangular single-line strings and replaces cell text, leaving additional paragraphs empty. Address a merged cell only once per matrix. Row formatting applies once per logical cell. Call sync before reading paragraphs of newly inserted cells. Example: await office.word.run(doc => { const t = doc.insertTable(8, 3); t.writeMatrix(0, 0, [["Name", "Team", "Date"]]); t.getRow(0).setFormat({fill:"#4B5320",font:{bold:true,color:"#FFFFFF"}}); doc.sync(); }); readMatrix() reads the whole Word table in one call. To read a rectangle, pass zero-based row and column followed by row and column counts (at most 65536 positions per call). Merged cells contain text only at the top-left coordinate, including when reading a slice. Covered and omitted grid positions are null, empty cells are the empty string, and multiple paragraphs in a cell are joined by newlines. Sync pending edits before reading. appendColumn adds an independent final grid column with the supplied first-row header and blank cells below. appendRow adds independent cells from left to right; omitted trailing values are blank. Sync before accessing new cells or looking up newly queued headers. getColumnByHeader matches trimmed first-row text case-sensitively, returns null for a missing header, and rejects duplicate matches. setRepeatHeaderRows takes a count of consecutive leading rows; zero clears repetition. Structural edits require an editable Word body table with tracked changes off. Appending columns requires rows that reach the final grid column. A named column accepts setValues(strings,{startRow}). startRow is a zero-based table row and defaults to 1, preserving the first-row header. Supply a nonempty contiguous list that fits existing rows. Omitted and covered merge positions reject the write. Other rows keep their contents. findRows matches all named fields by exact cell text (case-sensitive AND), skipping the first header row and covered cells. Named fields use unique, trimmed first-row headers. Use a single match for a single requested row. A row handle and its zero-based index follow the same row across sync. setValues updates only supplied fields. insertBefore/insertAfter insert real rows using the reference row for formatting. Supply a header-keyed record or positional text array; omitted cells start empty. Vertical merges crossing the insertion continue through the new row and cannot receive new text there. Sync before querying updated values or row positions. row.getValues(["Time","Agenda"]) reads the requested fields from one row using unique first-row headers. The returned record uses the supplied names as keys. A blank cell returns an empty string, a covered or omitted cell returns null, and paragraphs within a cell are joined with newlines. Sync queued writes before reading. deleteRow and deleteColumn take zero-based indices. Keep at least one row and column. A surviving merged cell keeps its anchor content. Sync after structural edits before addressing new positions. Tracked structures, legacy hMerge cells and deletion across protected document markers can reject the transaction. Cell, row and column setFormat accept verticalAlignment ("top", "center", "bottom") for the position of the text within the cell height. Row and column indices are zero-based. A merged cell is formatted once at its anchor. Paragraph alignment controls horizontal alignment. Use table.setAlignment("center") to position an inline table within the text area. Use table.getColumn(index).setWidth(points) for a fixed grid width (0.05 through 1584 points, rounded to a twip). Other grid column widths are retained; merged cells span the sum of their tracks. getLayout reads declared grid widths in points (null for unspecified tracks), table sizing mode and alignment at the anchor row. getWidth reads one track. Insert before or after a column found by header, e.g. table.getColumnByHeader("Friday")?.insertAfter({header:"Saturday"}). On an interior boundary of a horizontally merged cell the merge expands. Supply no header when the first row is merged across that boundary; the existing label is retained. Sync before reading the updated positions. mergeCells takes a zero-based rectangle. getCell(row,column).unmerge() splits its entire merged area. Merging preserves paragraphs in row order; splitting keeps the text in the top-left cell.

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
interface WordCellFormat {fill?: string; font?: WordFontFormat; verticalAlignment?: "top" | "center" | "bottom";}
interface WordCell {unmerge():void; getParagraphs(): WordParagraph[]; setFormat(format: WordCellFormat): void;}
interface WordTableColumn { readonly index: number; getWidth():number|null; setWidth(points:number):void; insertBefore(options?:{header?:string}):void; insertAfter(options?:{header?:string}):void; setValues(values: readonly string[], options?: {startRow?: number}): void; setFormat(format: WordCellFormat): void; }
type WordRowValues = Readonly<Record<string,string>>;
interface WordTableRow {readonly index: number; getValues(columns: readonly string[]): Readonly<Record<string,string|null>>; setFormat(format: WordCellFormat): void; setValues(values: WordRowValues): void; insertBefore(values: WordRowValues | readonly string[]): void; insertAfter(values: WordRowValues | readonly string[]): void;}
interface WordTable {
  mergeCells(rect:{row:number; column:number; rowCount:number; columnCount:number}):void;
  getLayout(): {mode:"fixed"|"autoFit"; alignment:"left"|"center"|"right"; columnWidths:(number|null)[]};
  setAlignment(alignment:"left"|"center"|"right"):void;
  before(): WordBodyPosition; after(): WordBodyPosition;
  appendColumn(options?: {header?: string}): void;
  appendRow(values?: string[]): void;
  deleteRow(index: number): void;
  deleteColumn(index: number): void;
  getColumn(column: number): WordTableColumn;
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

getSelectedRange returns the captured contiguous selection on the active worksheet, or null. getUsedRange returns a bounding rectangle of stored content, formulas or explicitly styled cells, or null on an empty sheet. Coordinates use A1 notation. A used rectangle can exceed the per-operation limit: read it in chunks. Pass {contentsOnly:true} to exclude style-only cells. addWorksheet(name) returns a handle immediately and becomes discoverable after sync. The workbook validates names case-insensitively, including hidden sheets. All sheet creations and writes in one script publish together and undo together. writeMatrix starts at one A1 cell, sizes the destination to the nonempty rectangular array and writes literal values (including strings starting with =); up to 65536 cells per call. getSelectedRanges returns every captured area, or an empty list. getWorksheets lists visible tabs; getHiddenWorksheets lists ordinarily hidden tabs. moveTo uses a one-based visible tab position. Saved handles retain their sheet identity after rename and moves. Changes are observable after sync. For example, for (const r of book.getSelectedRanges()) r.setFormat({numberFormat:"0.00%"}). To resize columns B through D use sheet.getRange("B1:D1").setColumnWidth(18). getPivotTables lists the report name and result range at discovery. refresh recalculates that report from its supported workbook source, including earlier queued edits. Retrieve the list again after refreshing to read new result bounds. getNamedRange uses worksheet-local names before workbook names. It returns the actual target range (worksheetName and address), or null for unavailable names, expressions, hidden targets or nonrectangular references. Queue worksheet or workbook recalculate after input changes, then sync before reading supported formula results. Worksheet recalculation uses worksheet scope; use workbook recalculation for cross-sheet dependencies. getNamedRanges() lists resolvable rectangular names on visible target worksheets, with original spelling. Local names of this worksheet come first, followed by workbook names. If the scopes contain the same spelling both entries appear. Each worksheetName and address identifies its actual destination, including for a shadowed workbook name. getOutlineGroups lists existing row and column outline groups. first and last are inclusive detail coordinates; summary identifies the adjacent summary row or column (all one-based). setCollapsed(true) collapses and false expands. Repeating the same state is a no-op. Re-enumerate after sync to read the current state. pivot.getFields() lists row, column, value and report-filter fields in declaration order within each role. Names preserve captions and case. Value fields include their aggregation. Filter selectedItems is null when the engine cannot resolve the selection. For an editable report filter, use its exact field name and unique availableItems labels with pivot.setFilterItems(field,items). Supply a nonempty final selection; supplying every label selects all. A changed selection refreshes that pivot in the same edit. Unavailable filters have canSetFilterItems false; duplicate labels and unsupported refreshes reject the edit. On visible worksheets getView returns the effective gridline visibility. setView changes only the supplied options. Page layout uses print gridlines, so setting a different gridline value in that mode fails. Sync before reading the resulting view. See worksheetCharts for native chart creation, source ranges, placement and updates. getFreezePanes returns frozen top-row and left-column counts. A normal split has zero frozen rows and columns. setFreezePanes replaces the pane configuration; use {rows:0,columns:0} to remove it. Leave at least one scrollable row and column. Switch out of page layout before freezing. getAutoFilter() returns the existing worksheet-level AutoFilter or null. Its address covers the saved filter range and columns lists its displayed header names. Use a unique header name or a zero-based index relative to that range; use indices for duplicate headers. setFilterValues accepts nonempty arrays of display strings, including the empty string for blanks. clearFilter removes the criterion on one column. Other columns retain their criteria; formal table filters are accessed through getTable(). For targets explicitly chosen with #, book.getMentionedObjects() returns typed handles in instruction order. book.getMentionedObject() returns the first or null. Use target.table for a named worksheet table, target.chart for a worksheet chart, or target.range for the A1 selection captured when chosen. Use sheet.addTable(range,{name:"Sales",hasHeaders:true}) to create a formal table on that sheet. The name must be unique in the workbook. With headers (default), blank names become Column1, Column2, etc., duplicates get numeric suffixes and numeric headings become display text. Formula headers and overlapping tables, filters, merges or pivots are rejected. With hasHeaders:false every source row remains data and column names are generated. Sync before reading the returned table. book.getCustomViews() lists existing saved workbook views with their id and name. Apply a returned view with view.apply() and book.sync(). The native workbook action restores the saved view across worksheets. This collection is empty when no saved views are available, including workbooks with formal tables.

```typescript
type ExcelObjectMention = {type:"table";table:ExcelTable}|{type:"chart";chart:ExcelChart}|{type:"range";range:ExcelRange};
interface ExcelCustomView {readonly id:string; readonly name:string; apply():void;}
interface ExcelWorkbook {
  getCustomViews():ExcelCustomView[];
  getMentionedObjects(): ExcelObjectMention[]; getMentionedObject(): ExcelObjectMention | null;
  getIconSources(): {id:string; name:string; aliases?:string[]}[];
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
interface ExcelAutoFilter {readonly address:string; readonly columns:readonly string[]; setFilterValues(column:string|number, values:readonly string[]):void; clearFilter(column:string|number):void;}
interface ExcelWorksheet {
  getAutoFilter(): ExcelAutoFilter | null;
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
  addTable(range:ExcelRange, options:{name:string; hasHeaders?:boolean}):ExcelTable;
  getTables(): ExcelTable[];
  getRange(address: string): ExcelRange;
}
```

```js
await office.excel.run(book => { const sheet = book.getActiveWorksheet(); sheet.getRange('C6').setFormulas([['=SUM(C1:C5)']]); book.sync(); });
```

## cells (xlsx)

Range reads/writes and formatting support up to 65,536 cells per call. Use matching rectangular matrices. Formulas start with =. The format patch sets absolute values; color and fill take #RRGGBB. A protected or merged non-anchor cell can reject the complete edit. numberFormat accepts Excel format codes, e.g. 0.00%. summarize visits stored cells without the matrix size limit; it includes numeric formula results, skips nonnumeric values and fails for unavailable formula results. Empty numeric sets have count and sum zero, other metrics null. Defaults to sum, average and count. getFormat reads base cell formatting; mixed fields or absent colors are null. Conditional and table overlays are excluded. fillFormula uses the top-left as the formula origin; relative references shift in both axes. copyFrom snapshots an equally sized source (including overlap); values copy typed results and clear corresponding blanks, formulas copy only formula cells and translate references, formats copy the base cell style. Errors/unavailable results cannot be pasted as values. findAll returns row-major A1 addresses (default first 1000; limit up to 65536). Search and replacement affect text constants only. Matching is case-sensitive, whole-cell by default; wholeCell:false matches literal substrings. matched/replaced count cells after sync. rowCount counts populated rows within the supplied range, including a header if selected. Font size is in points (1–409). visibleOnly().summarize() excludes manually hidden rows, filtered-out rows and hidden columns. clearContents({kind:"constants"}) clears stored constants, including text, numbers and booleans, and retains formulas and formatting. setRowHeight affects every intersecting row in points (0 < height <= 409.5); setColumnWidth affects intersecting columns in Excel character-width units (0 < width <= 255). A single sizing request covers at most 65,536 tracks. getFormulaErrors returns formula cells with typed calculation errors or valid saved error caches, including each A1 address, error code and formula (null if unavailable or hidden). Text constants, error-looking string results and unevaluated cells are skipped. Recalculate and sync first when fresh results are requested. A result exceeding the response limit requires a smaller rectangle. On a single cell getDataValidation returns its declared rule or null when no rule exists. For list rules choices contains the currently resolved options; [] means an empty list and null means unresolved. Other rule types have null choices. getMergedAreas() returns each intersecting merge once, with its full A1 address and top-left anchor, including anchors outside the queried range. autoFitColumns({maxWidth}) measures nonempty visible unmerged cells in the rectangle and sizes their entire columns. Empty and hidden columns keep their widths. The optional cap uses the same character units as setColumnWidth, default 255. getNotes() returns legacy cell notes in row and column order with address, author and text. Threaded comments are excluded. On a writable legacy note, note.setText(text) replaces the body with plain text (up to 32,767 UTF-16 units) and preserves the author and note placement. Re-query after sync for updated text. getHyperlinks() includes declared links intersecting the range and resolved HYPERLINK formulas. Each source rectangle appears once with its full address. Internal links identify a worksheet and cell. External links report their URL. getConditionalFormats() lists intersecting rules in priority order with full source areas, stopIfTrue and any resolved fill/font color. supported describes SDK interpretation of comparison, formula, duplicate or unique rules; other rule kinds retain their type and priority. Formulas are returned as stored. On a single cell getSuggestedAggregateRange() returns the contiguous numeric range above it or, failing that, to its left; null means no candidate. adjustDecimalPlaces(delta) accepts an integer from -30 to 30 and follows the toolbar display format, including currency, percent and value-specific General precision. Read modified/skipped after sync. Non-anchor merged cells and formats that cannot be adjusted further are skipped. A zero delta is a no-op. readPage reads the entire rectangle in worksheet order, including empty and hidden rows, without interpreting the first row as headers. Each returned row carries its one-based worksheet rowNumber and only the requested field arrays, with the same cell semantics as read(). The default field is values. Start with a null or omitted cursor; pass nextCursor back for the same range until null. limit counts rows (default up to 256); each page is limited to 65536 cells. A page may end early at the text budget; request fewer columns if a single row exceeds it. visibleOnly().readPage(options) uses the same cursor protocol, counting visible rows and returning only visible columns. columnAddresses lists the worksheet column letters corresponding to the field arrays. Visible blank rows are included. An entirely hidden rectangle returns no rows and a null cursor. setDataValidation writes an in-cell dropdown over this rectangle. Rules outside the rectangle retain their coverage. Supply nonempty text choices without commas or control characters. The inline list including delimiters and doubled quotes is limited to 255 UTF-16 code units. allowBlank defaults to true. Sync before reading back the rule. A whole, decimal or textLength rule uses finite inclusive minimum and maximum. Whole-number and text-length rules require safe integers; text lengths start at zero. Read getDataValidation() on a single cell after sync. Literal interval bounds are returned as numbers; expressions and references return null. range.getCurrentRegion() expands from the seed rectangle through neighboring populated rows and columns until completely empty boundaries. Formatting alone is empty. A formula returning empty text still counts. An isolated empty cell returns itself. Use the result as the range for worksheet.addTable. Use addConditionalFormat for persistent numeric or duplicate rules. Use a numeric fraction such as 0.8 for 80%. New rules follow existing priorities. fillBlanks writes a nonempty literal (including zero or false) into genuinely blank cells; existing constants, empty-string formulas, covered merge cells and spill results are preserved. Use visibleOnly:true to skip hidden columns and hidden or filtered rows. Read the filled count after sync. The existing 65536-cell rectangular write limit applies. clearDataValidation removes rules only inside the range, preserving cell values and validation on the remaining portions of each rule. autoFitRows({maxHeight}) measures displayed text, line breaks and wrapping at the effective column widths in the selected rectangle. Hidden or merged cells and empty rows are skipped. maxHeight is in points and defaults to 409.5. On a single cell, setHyperlink({location:"'Sales Summary'!A1"}) links to a worksheet destination; use {url:"https://example.com"} for an external link. clearHyperlink() removes the declared link. Both preserve the value, formula and formatting; a HYPERLINK formula continues to work. Use range.getCommentThreads({resolved:false}) for modern Excel discussions, their cell addresses, authors, replies and resolution. Legacy notes are separate: cell.addNote(text,{author}) creates one note on a single empty-of-notes cell, and note.delete() removes that legacy note. Sync before re-reading. Existing threads and protected sheets cannot be overwritten.

```typescript
type SummaryMetric = "rowCount" | "count" | "sum" | "average" | "min" | "max";
type ExcelValue = number | string | boolean | null;
type ExcelHyperlink = {readonly address:string; readonly tooltip:string} & ({readonly type:"internal"; readonly worksheetName:string; readonly targetAddress:string; readonly url:null} | {readonly type:"external"; readonly worksheetName:null; readonly targetAddress:null; readonly url:string});
interface ExcelFormat {bold?: boolean; italic?: boolean; name?: string; size?: number; underline?: "none"|"single"|"double"|"singleAccounting"|"doubleAccounting"; color?: string; fill?: string; numberFormat?: string; horizontalAlignment?: "general"|"left"|"center"|"right"|"fill"|"justify"|"distributed"|"centerContinuous"; verticalAlignment?: "top"|"center"|"bottom"|"justify"|"distributed"; wrapText?: boolean;}
interface ExcelFormulaError {readonly address: string; readonly code: string; readonly formula: string | null;}
interface ExcelDataValidation {readonly type: "any" | "list" | "whole" | "decimal" | "textLength" | "date" | "time" | "custom" | "unknown"; readonly operator: string | null; readonly minimum: number | null; readonly maximum: number | null; readonly allowBlank: boolean; readonly choices: string[] | null;}
interface ExcelConditionalFormat {readonly type:string; readonly supported:boolean; readonly priority:number; readonly stopIfTrue:boolean; readonly areas:readonly string[]; readonly operator:string|null; readonly formulas:readonly string[]; readonly format:{readonly fill?:string; readonly color?:string};}
interface ExcelRangePageRow {readonly rowNumber: number; readonly values?: ExcelValue[]; readonly formulas?: (string | null)[]; readonly text?: string[];}
type ExcelReadPageOptions = {fields?: ("values" | "formulas" | "text")[]; limit?: number; cursor?: number | null};
type ExcelConditionalRule = ({type:"cellIs"; operator:"equal"|"notEqual"|"lessThan"|"lessThanOrEqual"|"greaterThan"|"greaterThanOrEqual"; value:number} | {type:"duplicateValues"; operator?:never; value?:never}) & {format:{fill?:string; color?:string}};
interface ExcelThreadReply {readonly depth:number; readonly author:string; readonly text:string; readonly resolved:boolean;}
interface ExcelCommentThread {readonly address:string; readonly author:string; readonly text:string; readonly resolved:boolean; readonly replies:readonly ExcelThreadReply[];}
interface ExcelNote {readonly address:string; readonly author:string; readonly text:string; readonly canEdit:boolean; setText(text:string):void; delete():void;}
interface ExcelRange {
  clearDataValidation():void;
  fillBlanks(value:string | number | boolean, options?:{visibleOnly?:boolean}): {readonly filled:number};
  addConditionalFormat(rule:ExcelConditionalRule):void;
  setDataValidation(rule:{type:"list"; choices:readonly string[]; allowBlank?:boolean} | {type:"whole"|"decimal"|"textLength"; minimum:number; maximum:number; allowBlank?:boolean}): void;
  crossTab(options: ExcelCrossTabOptions): ExcelValue[][];
  readPage(options?: ExcelReadPageOptions): {rows: ExcelRangePageRow[]; nextCursor: number | null};
  getCurrentRegion(): ExcelRange;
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
  autoFitRows(options?: {maxHeight?:number}): void;
  setHyperlink(target:{url:string;location?:never}|{location:string;url?:never}):void;
  clearHyperlink():void;
  autoFitColumns(options?: {maxWidth?: number}): void;
  getHyperlinks(): ExcelHyperlink[];
  getConditionalFormats(): ExcelConditionalFormat[];
  addNote(text:string, options?:{author?:string}):void;
  getCommentThreads(options?:{resolved?:boolean}):ExcelCommentThread[];
  getNotes(): ExcelNote[];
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

getSelectedSlide returns the slide captured at invocation, with a one-based number. insertAfter returns a handle immediately. Repeated insertions at the same anchor retain call order; an explicit move resets that insertion sequence. Queue charts or text boxes on the returned slide, then sync once. getTextShapes returns slide-local text shapes in document order. Shape ids are snapshot-local. Text joins paragraphs with newlines; replacements stay within individual paragraphs. Matching read-only text rejects the transaction. Use slide.replaceAll for all local text shapes or shape.replaceAll for one shape. getSlides includes hidden slides in deck order. Slide positions and moveTo are one-based; handles retain slide identity after sync. Selected shape refers to the shape selected when the command opened. Applying fill requires a fillable shape. alignToSlide aligns the captured movable shape to the slide using its transformed bounds. Specify at least one axis; vertical center is middle. getShapes enumerates placed slide-local objects. Inspect name, type, text and transformed bounds in slide DIPs to distinguish duplicate names; canFill and canAlign describe supported operations. Re-enumerate after sync for current geometry. Shape ids remain valid during this script. For an editable shape or text box containing exactly one paragraph, use shape.setText(text) with text, including the empty string. Newlines become DrawingML soft line breaks in that same paragraph. It also fills an empty title paragraph without searching for old text. Paragraph formatting is preserved and replacement text inherits formatting at the insertion point. getShapes() exposes canSetText. Refresh the list after sync to read the new text. getTitleShape returns the first placed slide-local title or centered-title placeholder, including roles inherited from the layout. A slide without one returns null. Check canSetText before replacing a title. getSpeakerNotes() returns speaker-note paragraphs in order, preserving internal line breaks; a slide without notes returns an empty array. shape.getSize() reads dimensions before object rotation, in DIP. shape.setSize accepts width, height, or both (1 to 100000 DIP). One dimension scales proportionally; two dimensions require the document's aspect lock to be respected. Use canResize. Pictures retain integer frame sizes. slide.getSize() gives the page dimensions. getSelectedShape() returns the same descriptor and operations as getShapes(). setPosition({x,y}) places the upper-left corner of the rotated slide-space bounds; either axis may be omitted, and movement rounds to the nearest DIP. alignShapes(ids,{horizontal,vertical}) keeps the first shape fixed and aligns the other objects to its visible bounds. distributeShapes(ids,{axis:"horizontal"|"vertical"}) preserves the two outside objects in spatial order and equalizes the gaps between their visible bounds. Use distinct same-slide IDs and at least two for alignment or three for distribution; do not mix a group with its children. Objects that move must be movable. Requery getShapes() after sync for updated slide-space bounds. moveBy uses signed integer slide-space DIP offsets (right/down are positive). Check canMove. Moves accumulate in queue order and compose with setSize and alignToSlide. Discover slide-local chart handles with getCharts(). Read series and category labels first and disambiguate repeated names. Indices are zero-based. hasValueSource identifies a numeric range in the embedded workbook. setValues writes finite numbers to existing points, subject to workbook edit restrictions; each source cell can be targeted once per call. Data with no mapped embedded range is read-only. After sync reads reflect staged values; a successful script commits the workbook and chart caches together. For pieces or blocks, use location.fillableShapeCounts (current slide, non-title shapes, grouped by DrawingML geometry) to interpret the request. Inspect slide.getShapes() at execution: filter s.canFill, s.type === 'shape', !s.isTitle. Match the requested count and geometry from the slide, including unnamed SmartArt. For example, three pie shapes can be the three pieces; restrict to rect/roundRect only for explicitly rectangular objects. Exclude overlaid text boxes unless requested. When the targets are ambiguous, report the candidates and ask which to edit. Distribute palette colors across matching shapes in spatial order; for a shaded palette use a light and dark shade of each shape's own color. setFill('#EA4335') is solid; setFill({gradient:['#F28B82','#EA4335'],angle:45}) blends smoothly; setFill({bands:['#EA4335','#FBBC04','#34A853'],angle:0}) makes hard bands. For a shape with canSetOutline use shape.setOutline({color:'#4285F4',width:2}) for a blue 2 px border. Slide px are DIPs at 96 DPI. Supply color, width (0.1 to 512), or dash; omitted properties retain their current values. Queue setFill and setOutline on each target inside the same run before deck.sync(). geometry is the DrawingML preset name or null. isSmartArt identifies a projected diagram member. canFill indicates a writable source. Pass 2 to 16 #RRGGBB colors. Gradient stops are evenly spaced from the start to the end. Bands have equal widths and sharp boundaries. The optional clockwise angle is an integer from 0 to 359 degrees; 0 runs left to right. getFill and getOutline return resolved slide colors as #RRGGBB, opacity and gradient stop positions from 0 to 1, and a linear angle in degrees when available. Objects without paint information return null. Outline widths are in DIP. Set dash to solid, dot or dash, or color to null to remove the outline. Read again after sync. setSpeakerNotes replaces editable speaker notes with plain text, one paragraph per newline; an empty string clears them. Notes with protected or linked content can reject replacement. Shape handles expose rotation in degrees in [0, 360), clockwise in parent coordinates, including on locked objects. Check canRotate before editing. setRotation(degrees) sets an absolute angle and rotateBy(degrees) adds a signed angle. Both accept finite fractional degrees and wrap at 360. Calls accumulate in order and rotation reads on existing handles update after sync. Requery getShapes() to read updated bounds. For a group, getChildren() returns direct placed members in shape order; inspect child groups recursively. Root shapes have parentGroupId null. getCalloutTail() returns null or local tip x/y from the top left and protruding length in unrotated shape DIP. Rounded rectangular callouts with literal or default adjustments support setCalloutTail({lengthScale}) when canAdjustCalloutTail is true. The scale (0 through 100) is relative to the current protruding length, along the ray from the body center; 1 preserves it. getShadow() reads a supported outer shadow or null. On canSetShadow shapes, setShadow patches color, opacity [0,1], blur [0,1024] DIP and signed offsetX/offsetY (offset length up to 32768 DIP). A new shadow defaults to black at 40% opacity, blur 4 and offsets (3,3) DIP. clearShadow removes just the outer shadow. addTextBox inserts an editable, initially transparent text box on the specified slide, above existing shapes. Supply x/y in slide DIP within +/-100000 and width/height from 1 to 100000 DIP. Newlines are soft breaks. The returned shape can queue edits immediately; sync before native reads or enumeration. Handles are valid within this script. At most 256 boxes may be inserted per script. deck.addSlide({name?}) appends an empty slide using the captured slide’s master and a blank layout when available. Its handle can immediately queue content or moveTo(position). Sync before enumeration. slide.addChart accepts type "columnClustered" or "pie" (one series), optional title, nonempty category labels and named numeric series with one finite value per category. Optional bounds are in slide DIPs; the default covers the middle 80% of each dimension. The chart includes its own editable embedded worksheet. The returned handle accepts setValues immediately, and readData and getCharts after sync. A single script can create the slide and chart and undo both together. For real-world statistics use known source data, preserving the period, population and units. On chart handles with canSetCategoryIcons, deck.getIconSources() lists packaged messaging brand icons and available slide PNG/JPEG images. Use chart.setCategoryIcon(pointIndex, sourceId) to attach a centered image label to a category (a unique exact display name or zero-based index), or null to clear it. After sync chart.getCategoryIcons() returns the assigned indices and sources. Custom point labels are preserved. Icons follow the slice as values change. A chart part shared by multiple frames cannot be edited independently. For corresponding application logos use chart.applyAppIcons(); deck.sync(). This matches built-in or document images and lets the user apply available icons or pick missing files in chat. Never abort just because a logo is missing. For an explicit mapping use chart.setCategoryIcons([{category,source}]); null in a batch asks the user for that picture. Submit an interactive batch last. A single setCategoryIcon(category,null) still clears an icon. On standard slide charts with an existing editable title, setTitleAlignment('left'|'center'|'right') aligns the title across the chart width and retains its vertical placement. Works on a newly added titled chart in the same sync. getTitleAlignment() reads the uniform paragraph alignment, or null for a missing, mixed or unsupported alignment. Read again after sync to see an edit. Inspect canSetTitleAlignment for locked, shared, or unsupported charts. getMentionedObjects() returns all bound # objects in instruction order on the captured slide; getMentionedObject() returns the first or null. Use their shape IDs with alignShapes or distributeShapes. For editable shape text use shape.setTextFormat({name:"SimSun",size:24,bold:true}) and shape.setParagraphFormat({alignment:"center"}). This formats the paragraphs inside the frame. For an existing plain chart title use chart.setTitle(text) and setTitleAlignment. For a column or pie chart use chart.getSeries(), series.setFormat({fill:"#008050"}) or find a numeric category in series.getPoints() and call its setFormat. chart.update({legend:{position:"bottom"},dataLabels:{showPercentage:true}}) shows percentages on pie charts; use showValue for column charts. A source @ document can be used in the same command. Text formatting patches all editable paragraphs in the shape and retains omitted properties. Font size is in points and supports half-point increments. SmartArt and field text are excluded. canFormatText, canSetTitle and canFormat describe write availability. Linked chart titles remain linked and cannot be renamed. getSeries returns a snapshot; requery after sync for updated values. getFormat reports mixed label settings as null. For a slide-local shape with canSetZOrder, shape.setZOrder("front"|"back"|"forward"|"backward") changes drawing order within its parent. Front/back move to an extreme, forward/backward by one sibling. A group moves with its contents. Existing handles keep targeting the same object throughout the run. shape.findText performs a case-sensitive literal search within each editable paragraph. Format each hit with setTextFormat. Chart legend handles address categories for pies or series for columns. For shape fills pass {gradient:[...],angle,alpha:0.88} or {color:"#4285F4",alpha:0.88}. For a numeric chart point, point.getFormat() reads effective fill (#RRGGBB or null), alpha (0–1 or null) and fillSource (point, series or automatic). Copy a solid fill with target.setFormat({fill:paint.fill,alpha:paint.alpha}) when both are available. On a 2-D pie use point.setExplosion(15) to pull a single slice out by 15%, and point.getExplosion() to read it. Use chart.update({dataLabels:{showCategoryName:true,showPercentage:true,separator:" ",numberFormat:"0.0%"}}) for pie labels; point.setDataLabel({position:"outsideEnd"}) overrides one point. Change a 2-D pie angle with chart.setFirstSliceAngle(chart.getFirstSliceAngle()+60); subtract to turn counterclockwise. slide.addShape(type,bounds) creates a native preset shape with a visible blue fill and no outline. Use rect, roundRect or ellipse. Coordinates are slide-space DIP. Immediately queue text, fill, outline, alignment, stacking, rotation or resize operations on the returned handle and commit with sync(). addConnector(fromShape,toShape,{arrow:true}) connects two distinct ungrouped rectangles, rounded rectangles or ellipses on the same slide. Handles from addShape() work in the same batch. Endpoints attach to the nearest pair of connection sites and follow the shapes. Omit arrow for a plain line. slide.getComments() reads review threads on that slide. Anchors are slide-relative DIP coordinates. The shape is null for a position-only comment or an unavailable object association. Speaker notes are separate. Use shape.getHyperlinks() to inspect object click and hover targets. A link has trigger and one of slide, url or action. To change a click destination, check shape.canSetHyperlink, call shape.setHyperlink({slide:targetSlide}) or shape.clearHyperlink(), then sync. Use slides returned by this presentation; the hover action is preserved. slide.getTransition() reads the visual type, nominal effect durationMs (default 500, even when type is none), advanceOnClick and advanceAfterMs. null disables automatic advance; zero requests immediate advance. setTransition accepts a partial patch and preserves omitted fields, sounds and object animations. For slides 2 through 8 call deck.getSlides().slice(1,8).forEach(s => s.setTransition({type:"fade",durationMs:500,advanceAfterMs:5000,advanceOnClick:true})); deck.sync(). Timed playback follows the presentation-wide timings setting. slide.getAnimations() lists authoring effects in sequence order. Use shapeId to match slide.getShapes(). Read canEdit before changing an imported effect. Unrecognized compound effects are read-only. Read descriptors again after sync; ids are valid within this script. shape.addAnimation({effect:"fadeIn",start:"onClick",durationMs:800}) returns a handle immediately. For bullets use by:"paragraph". update patches only the specified fields. remove deletes one effect. moveBefore/moveAfter reorder in the same editable portion of a sequence. setTrigger({on:"click",shape:button}) starts the effect on clicking another shape on the same slide. durationMs is the behavior duration and delayMs is its start delay. Wipe directions are left/right/up/down. clearTrigger() returns a triggered effect to the end of the main click sequence, preserving its timing; on an ordinary main effect it is a no-op. copyTo(target) inserts an independent copy after the source in the same sequence and preserves its trigger. Consecutive copies from one source retain call order. Query shape/chart.getAnimationCapabilities() after synchronizing newly inserted targets. A reason code explains an unavailable operation. For a clockwise spin specify {effect:"rotation",degrees:90}; for 120% size use {effect:"scale",scale:1.2}. repeatCount counts cycles including the first, autoReverse plays back to the starting value per cycle. chart.addAnimation({by:"series"}) or {by:"category"} defaults to appear; animateBackground:true includes a separate grid/legend step. Series/category builds use appear or disappear and reveal or hide data at each step. Use by:"object" for continuous effects on the entire chart. A null repeatCount describes an imported non-editable repeat setting.

```typescript
interface SlideMention {readonly shape:SlideShape; readonly chart:SlideChart|null;}
interface SlideChartSeriesHandle {readonly index:number; readonly name:string; setFormat(format:ChartFillFormat):void; getPoints():ExcelChartPoint[];}
interface SlideTextRange {readonly text:string; setTextFormat(font:SlideTextFormat):void;}
interface SlideTextShape {findText(text:string):SlideTextRange[]; readonly id: number; setText(text: string): void; readonly text: string; replaceAll(needle: string, replacement: string, options?: ReplaceOptions): ReplacementResult;}
interface SlidePaint {readonly type: "none" | "solid" | "gradient" | "picture" | "pattern"; readonly color: string | null; readonly opacity: number | null; readonly angle: number | null; readonly stops: readonly {position:number; color:string; opacity:number}[];}
interface SlideOutline extends SlidePaint {readonly width:number; readonly dash:string;}
interface SlideShadow {color:string; opacity:number; blur:number; offsetX:number; offsetY:number;}
type SlideAnimationEffect = "appear"|"disappear"|"fadeIn"|"fadeOut"|"wipeIn"|"wipeOut"|"rotation"|"scale";
type SlideAnimationStart = "onClick"|"withPrevious"|"afterPrevious";
interface SlideAnimationOptions {effect:SlideAnimationEffect; start?:SlideAnimationStart; durationMs?:number; delayMs?:number; direction?:"left"|"right"|"up"|"down"; by?:"object"|"paragraph"|"series"|"category"; degrees?:number; scale?:number; repeatCount?:number; autoReverse?:boolean; animateBackground?:boolean;}
interface SlideAnimationCapabilities {readonly canAnimate:boolean; readonly canAnimateParagraphs:boolean; readonly canAnimateSeries:boolean; readonly canAnimateCategories:boolean; readonly reason:string; readonly paragraphReason:string; readonly chartReason:string;}
interface SlideObjectAnimation {readonly id:string; readonly shapeId:number|null; readonly effect:SlideAnimationEffect|"color"|"motionPath"|"unknown"; readonly start:SlideAnimationStart|"unknown"; readonly sequence:string; readonly triggerShapeId:number|null; readonly canEdit:boolean; readonly durationMs:number; readonly delayMs:number; readonly direction:string; readonly by:"object"|"paragraph"|"series"|"category"; readonly degrees:number; readonly scale:number; readonly repeatCount:number|null; readonly autoReverse:boolean; readonly animateBackground:boolean; clearTrigger():void; copyTo(target:SlideShape|SlideChart):SlideObjectAnimation; update(patch:Partial<SlideAnimationOptions>):void; remove():void; moveBefore(other:SlideObjectAnimation):void; moveAfter(other:SlideObjectAnimation):void; setTrigger(options:{on:"click";shape:SlideShape}):void;}
interface SlideShapeActions {readonly id: number; readonly canSetZOrder:boolean; setZOrder(direction:"front"|"back"|"forward"|"backward"):void; readonly canFill: boolean; readonly canMove:boolean; readonly canRotate:boolean; readonly rotation:number; setRotation(degrees:number):void; rotateBy(degrees:number):void; moveBy(delta:{x:number; y:number}): void; readonly canResize: boolean; getSize(): {width:number; height:number}; setSize(size: {width:number; height?:number}|{height:number; width?:number}): void; setPosition(position:{x:number; y?:number}|{y:number; x?:number}):void; setText(text: string): void; readonly canSetOutline: boolean; getFill(): SlidePaint | null; getOutline(): SlideOutline | null; setOutline(options: {color?: string | null; width?: number; dash?: "solid" | "dash" | "dot"}): void; setFill(fill: string | {alpha:number} | {color:string; alpha?:number} | {bands: readonly string[]; gradient?: never; angle?: number; alpha?:number} | {gradient: readonly string[]; bands?: never; angle?: number; alpha?:number}): void; alignToSlide(axes: {horizontal?: "left"|"center"|"right"; vertical?: "top"|"middle"|"bottom"}): void}
type SlideTextFormat = {name?:string; size?:number; bold?:boolean; italic?:boolean; color?:string};
type SlideHyperlink = {readonly trigger:"click"|"hover"} & ({readonly slide:PresentationSlide}|{readonly url:string}|{readonly action:string});
interface SlideShape extends SlideShapeActions {
  addAnimation(options:SlideAnimationOptions):SlideObjectAnimation; getAnimationCapabilities():SlideAnimationCapabilities;
  readonly canSetHyperlink:boolean; getHyperlinks():SlideHyperlink[]; setHyperlink(options:{slide:PresentationSlide}):void; clearHyperlink():void;
  findText(text:string):SlideTextRange[];
  readonly canFormatText:boolean; setTextFormat(font:{name?:string; size?:number; bold?:boolean; italic?:boolean; color?:string}):void; setParagraphFormat(options:{alignment:"left"|"center"|"right"}):void;
  readonly parentGroupId:number|null; getChildren():SlideShape[]; readonly canAdjustCalloutTail:boolean; getCalloutTail():{x:number; y:number; length:number}|null; setCalloutTail(options:{lengthScale:number}):void; readonly canSetShadow:boolean; getShadow():SlideShadow|null; setShadow(options:Partial<SlideShadow>):void; clearShadow():void;
  readonly name: string; readonly type: "shape" | "textBox" | "group" | "picture" | "connector" | "table" | "chart" | "graphic";
  readonly canSetText: boolean;
  readonly text: string; readonly geometry: string | null; readonly isTitle: boolean; readonly isSmartArt: boolean; readonly canAlign: boolean;
  readonly bounds: {x: number; y: number; width: number; height: number};
}
interface SlideChartSeries { readonly index:number; readonly name:string; readonly hasValueSource:boolean; readonly categories:readonly string[]; readonly values:readonly (number|null)[]; }
interface SlideChart { getAnimationCapabilities():SlideAnimationCapabilities; addAnimation(options:Partial<SlideAnimationOptions>):SlideObjectAnimation; getFirstSliceAngle():number; setFirstSliceAngle(degrees:number):void; getLegendEntries():ChartLegendEntry[];readonly canSetTitle:boolean; readonly canFormat:boolean; setTitle(text:string):void; getFormat():Pick<ExcelChartFormat,"legend"|"dataLabels"|"firstSliceAngle">; update(options:Pick<ExcelChartUpdate,"legend"|"dataLabels">):void; getSeries():SlideChartSeriesHandle[]; readonly canSetTitleAlignment:boolean; getTitleAlignment(): 'left'|'center'|'right'|null; setTitleAlignment(alignment:'left'|'center'|'right'):void; readonly canSetCategoryIcons:boolean; getCategoryIcons():{pointIndex:number;source:string}[]; applyAppIcons():void; setCategoryIcons(assignments:{category:string|number;source:string|null}[]):void; setCategoryIcon(category:string|number,source:string|null):void;  readonly id:number; readonly name:string; readonly title:string; readData():SlideChartSeries[]; setValues(points:readonly {seriesIndex:number; pointIndex:number; value:number}[]):void; }
interface SlideCommentReply {readonly author:string; readonly text:string; readonly depth:number; readonly resolved:boolean;}
interface SlideCommentInfo {readonly author:string; readonly text:string; readonly resolved:boolean; readonly anchor:{readonly x:number; readonly y:number}; readonly shape:SlideShape|null; readonly replies:readonly SlideCommentReply[];}
type SlideTransitionType = "none"|"fade"|"push"|"wipe"|"split"|"cut"|"cover"|"pull"|"wheel"|"blinds"|"checker"|"dissolve"|"strips"|"randomBar"|"plus"|"zoom"|"circle"|"diamond"|"wedge"|"morph";
interface SlideTransitionSettings {readonly type:SlideTransitionType|"unknown"; readonly durationMs:number; readonly advanceOnClick:boolean; readonly advanceAfterMs:number|null;}
interface SlideTransitionPatch {type?:SlideTransitionType; durationMs?:number; advanceOnClick?:boolean; advanceAfterMs?:number|null;}
interface PresentationSlide {getAnimations():SlideObjectAnimation[]; getTransition():SlideTransitionSettings; setTransition(patch:SlideTransitionPatch):void; getMentionedObjects():SlideMention[]; getMentionedObject():SlideMention|null; insertAfter(options?:{name?:string}):PresentationSlide; addChart(options:{type:"columnClustered"|"pie"; title?:string; categories:readonly string[]; series:readonly {name:string; values:readonly number[]}[]; bounds?:{x:number;y:number;width:number;height:number}}):SlideChart; addConnector(fromShape:SlideShapeActions,toShape:SlideShapeActions,options?:{arrow?:boolean}):void; addShape(type:"rect"|"roundRect"|"ellipse", bounds:{x:number; y:number; width:number; height:number}):SlideShape; addTextBox(options:{text:string; bounds:{x:number; y:number; width:number; height:number}}):SlideShape; getSize():{width:number; height:number}; alignShapes(ids:readonly number[], axes:{horizontal?:"left"|"center"|"right"; vertical?:"top"|"middle"|"bottom"}):void; distributeShapes(ids:readonly number[], options:{axis:"horizontal"|"vertical"}):void; readonly number: number; readonly name: string; readonly hidden: boolean; moveTo(position: number): void; setHidden(hidden: boolean): void; rename(name: string): void; getCharts(): SlideChart[]; getComments():SlideCommentInfo[]; getSpeakerNotes(): string[]; setSpeakerNotes(text: string): void; getTitleShape(): SlideShape | null; getShapes(): SlideShape[]; getSelectedShape(): SlideShape | null; getTextShapes(): SlideTextShape[]; replaceAll(needle: string, replacement: string, options?: ReplaceOptions): ReplacementResult;}
interface SlidePresentation {getIconSources():{id:string;name:string;aliases?:string[]}[]; addSlide(options?:{name?:string}):PresentationSlide; readonly commands: OfficeCommands; getSlides(): PresentationSlide[]; getSelectedSlide(): PresentationSlide; sync(): void;}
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

For a formal table use getTables(), getColumn(name), where or groupBy. getDataRange/getColumn omit header and totals, returning null when empty. For ordinary ranges the first row supplies headers. getColumnByHeader accepts an optional absolute worksheet headerRow. Names ignore case, unknown or duplicate names throw. Queries stream populated data rows (including hidden rows), omit entirely blank rows and do not change the sheet filter. Conditions combine with AND, compare typed scalars without conversion; contains is a literal text test. Numeric metrics skip nonnumbers. rowCount counts matching records including blank amounts; count counts numeric amounts. Query results may be written with setValues. After queued edits, sync before reading. Use selectColumns(names) on a table, header range or filtered rows. readPage returns rows in source order, with one-based worksheet rowNumber and typed values in requested order. Pass nextCursor unchanged to the same projection until null; keep source data unchanged while paging. Page capacity is at most 65536 returned cells. Results may be shorter for large text payloads. Append up to 65,536 cells using formal column names. Omit calculated columns. Set filters with a nonempty list of display strings, including an empty string for blanks. Sorting uses visible data rows and preserves the totals row. Sort keys are in priority order. visibleRows excludes filtered-out and manually hidden rows, retains requested columns and original worksheet row numbers, and composes with where, selectColumns, summarize and groupBy. getFilters returns saved criteria by column; kind and attributes use SpreadsheetML names. For a plain value list (canExtendValues), union its values with the new values before calling setFilterValues; the empty string includes blanks. getSort returns null if absent, else keys in priority order. Only when canExtend is true, map each key to {column,order} and append a new value key on a different column. Use reapplySort for saved complex rules. updateRowsByKey takes typed key fields and literal values for the columns to update. Text keys preserve case and leading zeros. All update records must match a unique data row, and calculated columns cannot be overwritten. Hidden rows are included. After sync, matched and modified count records and changed rows, respectively. rows.setFormat(columns,format) applies an ExcelFormat patch to those named columns on matching populated data rows. visibleRows() also respects hidden rows. Limit 65536 targeted cells per call. After sync, matched counts rows and modified counts changed cells. rows.setValues(record) updates named columns on the populated rows matching all filters at execution. It freezes the matching rows before writing, including when a target is a filter column. Strings are literal, null clears a cell. Limits, visibility, atomicity and result counts follow rows.setFormat. fillFormula targets one named column and requires the same-sheet A1 origin where the supplied formula is written conceptually. Relative references translate from that origin to the actual worksheet row, including gaps; absolute references stay fixed. After sync read matched rows and modified cells. upsertRowsByKey matches typed keys over the entire data body, including filtered rows. Text keys are case-sensitive and distinct from numbers. Input keys must be complete and unique, and complete source keys must be unique. Existing rows update only supplied non-key fields; new rows append in input order before any totals row using normal table extension rules. A key-only record ensures the row exists. Read inserted, modified and unchanged after sync; each input record counts once. Validation or extension failure rejects the script as a whole. reapplyFilters refreshes row visibility against all saved table criteria following edits and does nothing when there are no criteria. setColorFilter replaces the criterion on one named column with an exact #RRGGBB fill or font filter and preserves criteria on other columns. Use clearFilter(column) to remove it. setCustomFilter persists one comparison or two comparisons joined with AND or OR on a named column and keeps criteria on other columns. For numeric thresholds supply a finite number. contains takes a literal substring; wildcard characters in contains, eq and ne strings are escaped. Comparisons use native Excel filter semantics. Call clearFilter(column) to remove the rule. For an inclusive interval use table.setCustomFilter("Amount",{logic:"and",conditions:[{op:"gte",value:10000},{op:"lte",value:50000}]}). Setting a filter replaces the previous rule on that column. setTopBottomFilter("Sales",{direction:"top",count:10}) keeps the highest numeric items in original row order, including all ties at the cutoff. Use direction:"bottom" for the lowest. count is a whole number from 1 to 500 for items or from 1 to 100 with percent:true. Reapply after changing source values to recalculate the cutoff. crossTab groups records by two named columns, in order of first appearance. The matrix starts with a header row and a row-key column. Missing combinations are zero. Use metric:"rowCount" to count records or metric:"sum" with value naming a numeric column. Empty input returns just the row-header cell. Supports where and visibleRows. Output limit is 65536 cells. On a formal table, getHeaderRange() and getTotalsRange() return null when the respective row is absent. setStyleOptions patches only the specified options. Supply an Excel built-in style name or an existing workbook table style. The name is empty when the table has no explicit style name. Sync before rereading. findDuplicateKeys and compareByKey read populated data rows including hidden rows, excluding headers and totals. Supply distinct named key and value columns present in both tables. If columns is omitted, compare all non-key columns of the current table. An empty columns array compares key membership only. Numeric, boolean and string keys are distinct. Keys are case-sensitive by default; pass matchCase:false to ignore key letter case. By default rows with any null or empty-string key component are skipped; ignoreBlankKeys:false includes them and distinguishes null from an empty string. Value comparisons are exact. Added rows occur only in the receiver, removed rows only in the reference. Keys repeated in either table produce one duplicate result with worksheet row numbers on both sides. Results are snapshots in current table order followed by reference-only keys. Use readPage({limit,cursor}) on the same result until nextCursor is null. The default page size is 100 groups, maximum 4096. updateRowsByKey and upsertRowsByKey accept a column name or an ordered array of column names. Key components are typed, case-sensitive, and required in every input record. A duplicate table key fails the batch with its worksheet row numbers before writing. Rows missing part of a composite key are skipped; single-key writes still reject empty table keys. compareByKey also accepts office.reference.getTable(name) from the captured @ workbook. Column matching uses headers, not column order.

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
interface ExcelTableStyleOptions {name:string; showRowStripes:boolean; showColumnStripes:boolean; showFirstColumn:boolean; showLastColumn:boolean;}
type ExcelKeyOptions = {matchCase?: boolean; ignoreBlankKeys?: boolean};
interface ExcelKeyResult<T> {readPage(options?: {limit?: number; cursor?: number | null}): {rows: T[]; nextCursor: number | null};}
type ExcelTableChange = {kind:"added"; key:ExcelValue[]; currentRow:number} | {kind:"removed"; key:ExcelValue[]; referenceRow:number} | {kind:"changed"; key:ExcelValue[]; currentRow:number; referenceRow:number; fields:{column:string; before:ExcelValue; after:ExcelValue}[]} | {kind:"duplicate"; key:ExcelValue[]; currentRows:number[]; referenceRows:number[]};
interface ExcelTable {
  findDuplicateKeys(keys: readonly string[], options?: ExcelKeyOptions): ExcelKeyResult<{key:ExcelValue[]; rowNumbers:number[]}>;
  compareByKey(reference: ExcelTable | ReferenceExcelTable, options: ExcelKeyOptions & {keys:readonly string[]; columns?:readonly string[]}): ExcelKeyResult<ExcelTableChange>;
  crossTab(options: ExcelCrossTabOptions): ExcelValue[][];
  visibleRows(): ExcelRows;
  getFilters(): ExcelFilterRule[];
  getSort(): ExcelSortState | null;
  getHeaderRange(): ExcelRange | null; getTotalsRange(): ExcelRange | null;
  getStyleOptions(): Readonly<ExcelTableStyleOptions>; setStyleOptions(patch:Partial<ExcelTableStyleOptions>):void;
  appendRows(records: ReadonlyArray<Readonly<Record<string, ExcelValue>>>): void;
  updateRowsByKey(keyColumn: string | readonly string[], records: ReadonlyArray<Readonly<Record<string, ExcelValue>>>): {readonly matched: number; readonly modified: number};
  upsertRowsByKey(keyColumn: string | readonly string[], records: ReadonlyArray<Readonly<Record<string, ExcelValue>>>): {readonly inserted: number; readonly modified: number; readonly unchanged: number};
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

getCharts lists chart objects recognized by the worksheet drawing reader. Use the worksheet and its drawing id to distinguish repeated titles. type is other for other chart families. source is null unless all series form one header row and contiguous category/value columns. placement reports the two worksheet cell anchors or null for other anchor kinds and grouped charts. A grouped chart has no independent worksheet placement. addChart binds the first column as categories and the top row as series names; each remaining column is a numeric series. Pass a range on any visible worksheet in this workbook. The source must contain at least two rows and columns, at most 255 series, 32768 data rows and 65536 cells. Use existing range queries and writeMatrix to summarize detail records first. Placement uses the top-left edges of two cells, in increasing row and column order. If omitted, placement is chosen automatically. New handles can queue further edits immediately; sync before reading their properties. setSource rebinds a two-dimensional column chart; update changes only supplied properties. Use getCharts again after changes through another handle. Edits publish and undo with the other operations in the same run. book.getSelectedChart() returns the worksheet chart selected at submission, or null. readData() returns the rendered series in display order using current worksheet values after sync, with zero-based indices and null for missing numbers. Up to 65536 points. update({legend:{position:"bottom"},dataLabels:{showValue:true}}) positions the legend and shows values on a vertical column chart. A legend position shows the legend. Use legend:{visible:false} to remove it or {visible:true} to show it. Removing a legend also removes its legend-specific formatting. Label changes retain formatting and custom label text. On a vertical column chart, categoryAxis.labelRotation accepts whole degrees from -90 to 90. Use 90 for clockwise vertical category labels, -90 for counterclockwise, or 0 for horizontal. The axis title and data labels keep their formatting. On a text category axis labelInterval:2 displays every second label while retaining rotation. On a linear value axis set minimum, maximum and majorUnit individually; null restores the automatic setting for that field. A date axis uses calendar units and does not accept labelInterval. Logarithmic bounds must be positive; explicit majorUnit is for linear axes. On clustered and stacked column charts getSeries() includes series hidden by worksheet filtering and returns chart-local DrawingML IDs and resolved names. Match a requested name uniquely before calling series.setFormat({fill:"#008050"}). The handle targets the same series across worksheet filters. After replacing the source, rediscover series. Explicit point colors and negative-value overrides are retained. For supported column charts getFormat reads effective category label rotation in degrees; automatic label intervals and numeric axis settings are null. A hidden legend has null position. Mixed value-label visibility yields null. series.getFormat returns effective #RRGGBB for automatic, RGB and theme fills, plus the theme key when present; none and other fills have null color. series.getPoints lists plotted numeric points under current chart visibility settings. Each point carries its original zero-based sourceIndex; use its setFormat({fill:"#FF8800"}) to recolor that point. Match series and category names explicitly and disambiguate repeats. Rediscover points after rebinding chart data. For a pie chart, bind exactly two columns and use dataLabels:{showPercentage:true} for percentage labels. Column axis settings require a column chart. Use book.getIconSources() for built-in brands and document pictures. For an editable 2D pie use chart.setCategoryIcon(categoryNameOrIndex, source.id) and book.sync(); pass null to remove it. chart.getCategoryIcons() lists assigned point indices. Names must match exactly once. Indices are zero-based. Indices refer to visible categories in readData(). For corresponding application logos use chart.applyAppIcons(); book.sync(). This matches built-in or document images and lets the user apply available icons or pick missing files in chat. Never abort just because a logo is missing. For an explicit mapping use chart.setCategoryIcons([{category,source}]); null in a batch asks the user for that picture. Submit an interactive batch last. A single setCategoryIcon(category,null) still clears an icon. Use chart.getLegendEntries() and entry.setTextFormat({bold:true,color:"#4472C4"}) to style one entry. For a numeric chart point, point.getFormat() reads effective fill (#RRGGBB or null), alpha (0–1 or null) and fillSource (point, series or automatic). Copy a solid fill with target.setFormat({fill:paint.fill,alpha:paint.alpha}) when both are available. On a 2-D pie use point.setExplosion(15) to pull a single slice out by 15%, and point.getExplosion() to read it. Use chart.update({dataLabels:{showCategoryName:true,showPercentage:true,separator:" ",numberFormat:"0.0%"}}) for pie labels; point.setDataLabel({position:"outsideEnd"}) overrides one point. Change a 2-D pie angle with chart.setFirstSliceAngle(chart.getFirstSliceAngle()+60); subtract to turn counterclockwise.

```typescript
type ExcelColumnChartType = "columnClustered" | "columnStacked";
type ExcelChartType = ExcelColumnChartType | "pie";
interface ExcelChartFormat {firstSliceAngle:number|null; categoryAxis:{labelRotation:number; labelInterval:number|null}; valueAxis:{minimum:number|null; maximum:number|null; majorUnit:number|null}; legend:{visible:boolean; position:"left"|"right"|"top"|"bottom"|"topRight"|null}; dataLabels:{showValue:boolean|null; showPercentage:boolean|null};}
interface ExcelSeriesFormat {fill:string|null; fillSource:"automatic"|"rgb"|"theme"|"none"|"other"; theme:string|null;}
interface ExcelChartSeries {readonly index: number; readonly name: string; readonly hasValueSource: boolean; readonly categories: readonly string[]; readonly values: readonly (number | null)[];}
interface ExcelChartSeriesHandle {readonly id: string; readonly name: string; getFormat(): ExcelSeriesFormat; setFormat(format: ChartFillFormat): void; getPoints(): ExcelChartPoint[];}
interface ExcelChartPlacement {from: string; to: string;}
interface ExcelChartUpdate {categoryAxis?: {labelRotation?: number; labelInterval?: number | null}; valueAxis?: {minimum?: number | null; maximum?: number | null; majorUnit?: number | null}; legend?: {visible?: boolean; position?: "left"|"right"|"top"|"bottom"|"topRight"}; dataLabels?:ChartDataLabelOptions; title?: string; type?: ExcelChartType; placement?: ExcelChartPlacement;}
interface ExcelChartOptions extends ExcelChartUpdate {type: ExcelChartType; source: ExcelRange;}
interface ExcelChart { getFirstSliceAngle():number; setFirstSliceAngle(degrees:number):void; getLegendEntries():ChartLegendEntry[]; readonly canSetCategoryIcons:boolean; getCategoryIcons():{pointIndex:number;source:string}[]; applyAppIcons():void; setCategoryIcons(assignments:{category:string|number;source:string|null}[]):void; setCategoryIcon(category:string|number,source:string|null):void;
  getFormat(): ExcelChartFormat;
  getSeries(): ExcelChartSeriesHandle[];
  readData(): ExcelChartSeries[];
  readonly id: string; readonly title: string; readonly type: ExcelChartType | "other";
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

## wordCharts (docx)

A position inserts sibling paragraphs or editable native charts next to a body table or chart, including a table at the end of the document. Queue the chart and its following note together, then sync. getCharts enumerates body charts. Read properties and data after sync. Imported missing values read as null. setData requires finite numbers and one value per category; pie takes exactly one series. Supports pie and clustered column writes with up to 32768 categories, 255 series and 65536 total points. Data is saved both in the chart cache and its embedded workbook. update changes only the supplied properties. Percentage labels apply to pie charts. Use values from the document or supplied by the user. Use doc.getIconSources() for built-in brands and document pictures. For an editable 2D pie use chart.setCategoryIcon(categoryNameOrIndex, source.id) and doc.sync(); pass null to remove it. chart.getCategoryIcons() lists assigned point indices. Names must match exactly once. Indices are zero-based. For corresponding application logos use chart.applyAppIcons(); doc.sync(). This matches built-in or document images and lets the user apply available icons or pick missing files in chat. Never abort just because a logo is missing. For an explicit mapping use chart.setCategoryIcons([{category,source}]); null in a batch asks the user for that picture. Submit an interactive batch last. A single setCategoryIcon(category,null) still clears an icon. For an editable body pie or clustered column chart, getSeries() returns named series in display order. Use series.setFormat({fill:"#008050"}) for a series or series.getPoints() and point.setFormat({fill:"#FF8800"}) for a numeric category. Point sourceIndex is zero-based. Explicit colors on other points are preserved. Sync after insertion or replacing data before discovering series and points. For a legend label such as WhatsApp in a body pie chart, find the unique entry by name in chart.getLegendEntries(), then call entry.setTextFormat({bold:true,color:"#C23B22"}). This changes the legend text; change the slice separately with point.setFormat({fill:"#C23B22"}). Entries use category names for pie charts and series names for clustered columns; hidden legends or entries are omitted. Sync and rediscover entries after replacing data. To change only the opacity of a named pie slice, call getSeries()[0].getPoints().find(p=>p.category===name).setFormat({alpha:0.88}). alpha ranges from 0 (transparent) to 1 (opaque); fill is optional. On a 2-D pie chart, getFirstSliceAngle() returns the clockwise angle of its first slice from 12 o'clock (0–359, default 0). setFirstSliceAngle(degrees) accepts signed whole degrees and wraps full turns. To rotate by a relative amount, add it to the current angle; subtract to rotate counterclockwise. Sync before reading back a queued change. For a numeric chart point, point.getFormat() reads effective fill (#RRGGBB or null), alpha (0–1 or null) and fillSource (point, series or automatic). Copy a solid fill with target.setFormat({fill:paint.fill,alpha:paint.alpha}) when both are available. On a 2-D pie use point.setExplosion(15) to pull a single slice out by 15%, and point.getExplosion() to read it. Use chart.update({dataLabels:{showCategoryName:true,showPercentage:true,separator:" ",numberFormat:"0.0%"}}) for pie labels; point.setDataLabel({position:"outsideEnd"}) overrides one point. Change a 2-D pie angle with chart.setFirstSliceAngle(chart.getFirstSliceAngle()+60); subtract to turn counterclockwise. For Word use point.setValue(value) to update a single numeric value in the embedded sheet and chart cache or in a literal series.

```typescript
interface WordChartPoint extends ExcelChartPoint {setValue(value:number):void;}
interface WordChartSeriesHandle {readonly index:number; readonly name:string; setFormat(format:ChartFillFormat):void; getPoints():WordChartPoint[];}
type WordChartType = "pie" | "columnClustered";
interface WordChartData { categories: string[]; series: {name: string; values: number[]}[]; }
interface WordChartDisplay { title?: string; legend?: {visible?: boolean; position?: "left"|"right"|"top"|"bottom"|"topRight"}; dataLabels?:ChartDataLabelOptions; }
interface WordBodyPosition { insertParagraphs(paragraphs: string[]): void; insertChart(options: WordChartData & WordChartDisplay & {type: WordChartType}): WordChart; }
interface WordChart { getFirstSliceAngle():number; setFirstSliceAngle(degrees:number):void; getLegendEntries(): ChartLegendEntry[]; getSeries():WordChartSeriesHandle[]; readonly canSetCategoryIcons:boolean; getCategoryIcons():{pointIndex:number;source:string}[]; applyAppIcons():void; setCategoryIcons(assignments:{category:string|number;source:string|null}[]):void; setCategoryIcon(category:string|number,source:string|null):void; readonly id: string; readonly title: string; readonly type: WordChartType | "other"; before(): WordBodyPosition; after(): WordBodyPosition; readData(): {categories:string[]; series:{name:string; values:(number|null)[]}[]}; setData(data: WordChartData): void; update(display: WordChartDisplay): void; }
type WordLegendEntry = ChartLegendEntry;
```

```js
await office.word.run(doc => {
  const [table] = doc.body.getTables();
  if (!table) return;
  const chart = table.after().insertChart({type:'pie', title:'Votes', categories:['Yes','No'], series:[{name:'Votes',values:[3,1]}], dataLabels:{showPercentage:true}});
  chart.after().insertParagraphs(['Source: four votes in this example.']);
  doc.sync();
});
```
