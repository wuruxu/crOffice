// Installed in a fresh context for each invocation. Document offsets are UTF-16.
(function createOffice(native, metadata, selection) {
  let active = false;
  let invoked = false;
  let completed = false;
  const pending = [];
  let edited = false;
  let exclusive = false;

  function call(request, write = false) {
    if (!active) throw new Error("Document objects require an active run callback.");
    const response = JSON.parse(native(JSON.stringify(request), write));
    if (response?.error) throw new Error(response.error);
    return response;
  }

  /** @param {any} edit @param {((value: any) => void)=} receive */
  function queue(edit, receive = undefined) {
    if (!active) throw new Error("Document objects require an active run callback.");
    const standalone = ["history", "insertParagraphs", "createDraft"].includes(edit.op);
    if (exclusive || (standalone && edited))
      throw new Error("Run history commands or multi-paragraph insertion as the only edit.");
    edited = true;
    exclusive = standalone;
    const at = new Error().stack?.split("\n").find(line => line.includes("croffice-user-script:"));
    pending.push({edit, at, receive});
  }

  function checkCommentAuthor(author) {
    if (typeof author !== "string" || !author.trim() || /[\x00-\x1f\ufffe\uffff]/u.test(author))
      throw new TypeError("Supply a nonempty, single-line comment author.");
  }

  function replace(scope, needle, replacement, options = {}) {
    return replacementResult({op: "replaceAll", scope, needle, replacement, options: {...options}});
  }

  function replacementResult(edit) {
    let result;
    const read = () => {
      if (!result) throw new Error("Call sync() before reading the replacement result.");
      return result;
    };
    queue(edit, value => { result = value; });
    return Object.freeze({
      get matched() { return read().matched; },
      get replaced() { return read().replaced; },
      get pageNumber() { return read().pageNumber; },
    });
  }

  /** @returns {WordSearch} */
  function search(scope) {
    return {
      findAll(needle, options = {}) {
        return call({op: "findAll", scope, needle, options}).map(range);
      },
      replaceAll(needle, replacement, options) {
        return replace(scope, needle, replacement, options);
      },
    };
  }

  function draftParagraphs(paragraphs) {
    return paragraphs.map(p => typeof p === "string" ? {role: "body", text: p} : {role: p.role, text: p.text});
  }

  const tableHandles = new Map();
  let capturedTableRow;

  /** @param {WordTableOptions=} options */
  function queueTable(op, target, rows, columns, options = {}) {
    if (!options || typeof options !== "object" || Array.isArray(options) ||
        Object.keys(options).some(key => key !== "headerFill"))
      throw new TypeError("Expected table options with an optional headerFill.");
    if (!Number.isSafeInteger(rows) || !Number.isSafeInteger(columns) || rows < 1 || columns < 1 || columns > 63 || rows * columns > 200000)
      throw new RangeError("Invalid table dimensions.");
    let first;
    queue({op, ...target, rows, columns, headerFill: options.headerFill}, id => {
      first = id;
      tableHandles.set(id, handle);
    });
    const handle = tableHandle(rows, columns, () => first, (row, col) => ({
      key: row * columns + col,
      ids() {
        if (first === undefined) throw new Error("Sync before reading newly inserted paragraphs.");
        return [first + row * columns + col];
      },
    }));
    return handle;
  }

  function wordBookmark(name) {
    return Object.freeze({name, getRanges: () => call({op: "bookmarkRanges", name}).map(range)});
  }

  /** @param {() => string} id @returns {WordCommentHandle} */
  function commentHandle(id) {
    return Object.freeze({
      get id() { return id(); },
      getAnchorRanges: () => call({op: "commentAnchorRanges", id: id()}).map(range),
      delete() { queue({op: "deleteComment", get id() { return id(); }}); },
      setText(text) {
        if (typeof text !== "string" || !text.trim()) throw new TypeError("Supply nonempty comment text.");
        queue({op: "setCommentText", get id() { return id(); }, text});
      },
      setFormat(format) {
        if (!format || typeof format !== "object" || Array.isArray(format) || !Object.keys(format).length ||
            Object.keys(format).some(key => !["bold", "color"].includes(key)) ||
            ("bold" in format && typeof format.bold !== "boolean") ||
            ("color" in format && (typeof format.color !== "string" || !/^#[0-9a-f]{6}$/i.test(format.color))))
          throw new TypeError("Set bold or a #RRGGBB comment color.");
        queue({op: "formatComment", get id() { return id(); }, bold: format.bold, color: format.color});
      },
      /** @param {string} text @param {{author?:string}=} options */
      reply(text, options = {}) {
        if (typeof text !== "string" || !text.trim()) throw new TypeError("Supply nonempty reply text.");
        if (!options || typeof options !== "object" || Array.isArray(options) ||
            Object.keys(options).some(key => key !== "author")) throw new TypeError("Expected reply author options.");
        if ("author" in options) checkCommentAuthor(options.author);
        queue({op: "replyToComment", get id() { return id(); }, text, author: options.author});
      },
      setAuthor(author) {
        checkCommentAuthor(author);
        queue({op: "setCommentAuthor", get id() { return id(); }, author});
      },
    });
  }

  function wordNotes(kind) {
    const notes = new Map();
    for (const {id, index, text, canEdit} of call({op: "wordNotes", kind})) {
      if (!notes.has(id)) notes.set(id, []);
      notes.get(id).push(Object.freeze({index, text, canEdit, setText(value) {
        if (typeof value !== "string") throw new TypeError("Expected note paragraph text.");
        queue({op: "setWordNoteParagraph", kind, id, index, text: value});
      }}));
    }
    return Array.from(notes, ([id, paragraphs]) => Object.freeze({id, getParagraphs: () => paragraphs.slice()}));
  }

  /** @returns {WordRange} */
  function range(target) {
    const read = () => call({op: "read", ...target});
    function setFormat(format) {
      queue({op: "format", ...target, format: {...format}});
    }
    const font = /** @type {WordFont} */ ({});
    for (const key of ["bold", "italic", "name", "size", "color", "highlight", "strike", "underline", "baseline"]) {
      Object.defineProperty(font, key, {
        get: () => read().font[key],
        set: value => setFormat({[key]: value}),
      });
    }
    return Object.freeze({
      ...search(target),
      get text() { return read().text; },
      set text(value) { queue({op: "replace", ...target, text: value}); },
      addComment(text, format = {}) {
        if (typeof text !== "string" || !text.trim()) throw new TypeError("Supply nonempty comment text.");
        if (!format || typeof format !== "object" || Array.isArray(format) ||
            Object.keys(format).some(key => key !== "bold" && key !== "color" && key !== "author") ||
            ("bold" in format && typeof format.bold !== "boolean") ||
            ("color" in format && (typeof format.color !== "string" || !/^#[0-9a-f]{6}$/i.test(format.color))))
          throw new TypeError("Use a boolean bold value and a #RRGGBB comment color.");
        if ("author" in format) checkCommentAuthor(format.author);
        let created;
        queue({op: "wordAddComment", ...target, text, format: {...format}}, id => { created = id; });
        return commentHandle(() => {
          if (created === undefined) throw new Error("Sync before reading a new comment.");
          return created;
        });
      },
      addBookmark(name) {
        queue({op: "wordAddBookmark", ...target, name});
        return wordBookmark(name);
      },
      getHyperlinks: () => call({op: "wordHyperlinks", ...target}),
      setHyperlink(link) {
        if (!link || Object.keys(link).length !== 1 || !("bookmark" in link || "url" in link))
          throw new TypeError("Specify a bookmark or URL.");
        queue({op: "wordSetHyperlink", ...target, bookmark: link.bookmark, url: link.url});
      },
      getFormatRuns: () => call({op: "wordFormatRuns", ...target}).map(span => ({...span,
        range: range({...target, start: span.start, end: span.end})})),
      setCharacterStyle: style => queue({op: "wordCharacterStyle", ...target, style}),
      clearDirectFormatting: () => queue({op: "wordClearDirectFormatting", ...target}),
      clearHyperlink: () => queue({op: "wordClearHyperlink", ...target}),
      font: Object.freeze(font),
      setFormat,
      insertParagraphs(paragraphs) {
        queue({op: "insertParagraphs", ...target, paragraphs: draftParagraphs(paragraphs)});
      },
      insertTableAfter(rows, columns, options) { return queueTable("insertTable", target, rows, columns, options); },
    });
  }

  /** @returns {WordParagraph} */
  function paragraph(id) {
    const describe = () => call({op: "paragraph", id});
    return Object.freeze({
      get text() { return describe().text; },
      get editable() { return describe().editable; },
      get styleId() { return describe().styleId; },
      get outlineLevel() { return describe().outlineLevel; },
      get alignment() { return describe().alignment; },
      set alignment(value) { queue({op: "align", id, alignment: value}); },
      setStyle: style => queue({op: "setStyle", id, style}),
      get paragraphFormat() { return Object.freeze(describe().paragraphFormat); },
      setParagraphFormat(format) { queue({op: "paragraphFormat", id, format: {...format}}); },
      get range() {
        const p = describe();
        return range({id, start: 0, end: p.text.length, version: p.version});
      },
      getRange(start, end) {
        const p = describe();
        if (!Number.isInteger(start) || !Number.isInteger(end) ||
            start < 0 || start > end || end > p.text.length) throw new RangeError("Invalid text range.");
        return range({id, start, end, version: p.version});
      },
    });
  }

  /** @returns {WordStory} */
  function story(section, header, kind = "default") {
    const scope = {section, header, kind};
    return Object.freeze({
      ...search(scope),
      getParagraphs: () => call({op: "story", ...scope}).map(paragraph),
      setText: text => queue({op: "setStoryText", ...scope, text}),
      makeIndependent: () => queue({op: "independent", ...scope}),
    });
  }

  /** @returns {WordTable} */
  function table(entries) {
    const first = entries[0].id;
    if (tableHandles.has(first)) return tableHandles.get(first);
    const byRow = new Map();
    const bySource = new Map();
    let columns = 0;
    for (const entry of entries) {
      if (!byRow.has(entry.row)) byRow.set(entry.row, new Map());
      const row = byRow.get(entry.row);
      if (!row.has(entry.column)) row.set(entry.column, {start: entry.column, span: entry.span, ids: [], anchor: entry.anchor});
      const cell = row.get(entry.column);
      cell.ids.push(entry.id);
      if (entry.anchor === undefined) bySource.set(entry.source, cell);
      columns = Math.max(columns, entry.columns || 0, entry.column + entry.span);
    }
    const rows = [...byRow.keys()].sort((a, b) => a - b);
    const handle = tableHandle(rows.length, columns, () => first, (row, column) => {
      const cells = byRow.get(rows[row]);
      let cell = cells.get(column);
      if (!cell) {
        for (const candidate of cells.values()) {
          if (column > candidate.start && column < candidate.start + candidate.span) { cell = candidate; break; }
        }
      }
      const covered = cell && (cell.start !== column || cell.anchor !== undefined);
      const vertical = cell?.anchor !== undefined;
      if (vertical) cell = bySource.get(cell.anchor);
      return cell ? {key: cell.ids[0], covered, vertical, ids: () => cell.ids} : null;
    });
    tableHandles.set(first, handle);
    const caretCell = metadata.hasSelection && entries.find(entry => entry.id === selection);
    if (caretCell) capturedTableRow = handle.getRow(rows.indexOf(caretCell.row));
    return handle;
  }

  function currentTable() {
    if (!metadata.hasSelection) return null;
    const entries = call({op: "currentTable"});
    return entries ? table(entries) : null;
  }

  function wordChartDisplay(options) {
    if (!options || typeof options !== "object" || Array.isArray(options) ||
        Object.keys(options).some(key => !["title", "legend", "dataLabels"].includes(key)))
      throw new TypeError("Expected title, legend or dataLabels for the Word chart.");
    return chartPatch(options, false);
  }

  function chartSeriesData(data) {
    if (!data || !Array.isArray(data.categories) || !Array.isArray(data.series) ||
        data.categories.some(value => typeof value !== "string") ||
        data.series.some(item => typeof item?.name !== "string" || !Array.isArray(item.values) ||
            item.values.some(value => !Number.isFinite(value))))
      throw new TypeError("Supply category names and named series with finite numeric values.");
    return {categories: [...data.categories], series: data.series.map(item => ({name: item.name, values: [...item.values]}))};
  }

  function categoryIconMethods(read, categories, write) {
    return {
      getCategoryIcons: read,
      applyAppIcons() {
        const names = categories();
        if (!names?.length || names.length > 256) throw new RangeError("Expected 1–256 pie categories.");
        const sources = call({op: "chartIconSources"});
        const existing = new Map(read().map(point => [point.pointIndex, point.source]));
        const key = name => name.normalize("NFKC").trim().toLowerCase().replace(/[ _-]/g, "");
        const assignments = [];
        names.forEach((name, category) => {
          const keys = name.normalize("NFKC").split("/").map(key);
          const matches = sources.filter(item => [item.name.replace(/\.(?:png|jpe?g)$/i, ""), ...(item.aliases || [])]
              .some(alias => keys.includes(key(alias))));
          const brands = matches.filter(item => item.id.startsWith("brand:"));
          const choices = brands.length ? brands : matches;
          const source = choices.length === 1 ? choices[0].id : null;
          if (source || !existing.has(category)) assignments.push({category, source});
        });
        if (assignments.length) write({assignments});
      },
      setCategoryIcons(assignments) {
        if (!Array.isArray(assignments) || !assignments.length || assignments.length > 256 ||
            assignments.some(row => !row || !(typeof row.category === "string" ||
                (Number.isSafeInteger(row.category) && row.category >= 0)) ||
                !(row.source === null || (typeof row.source === "string" && row.source.length))))
          throw new TypeError("Supply categories with source IDs, or null for icons to choose.");
        write({assignments: assignments.map(({category, source}) => ({category, source}))});
      },
      setCategoryIcon(category, source) {
        if (!(typeof category === "string" || (Number.isSafeInteger(category) && category >= 0)) ||
            (source !== null && (typeof source !== "string" || !source.length)))
          throw new TypeError("Specify a pie category name or index and an icon source ID or null.");
        write({category, source: source ?? ""});
      },
    };
  }

  function legendHandles(entries, write) {
    return entries.map(({index, name}) => Object.freeze({index, name, setTextFormat(format) {
      if (!format || !Object.keys(format).length || Object.keys(format).some(k => !["bold","color"].includes(k)) ||
          ("bold" in format && typeof format.bold !== "boolean") ||
          ("color" in format && !/^#[0-9a-f]{6}$/i.test(format.color))) throw new TypeError("Supply bold or an RGB text color.");
      write({index, name, ...format});
    }}));
  }

  function seriesPaint(format) {
    if (!format || !Object.keys(format).length || Object.keys(format).some(key => key !== "fill" && key !== "alpha") ||
        ("fill" in format && (typeof format.fill !== "string" || !/^#[0-9a-f]{6}$/i.test(format.fill))) ||
        ("alpha" in format && (!Number.isFinite(format.alpha) || format.alpha < 0 || format.alpha > 1)))
      throw new TypeError("Specify an RGB fill or alpha from 0 to 1.");
    return {...format};
  }

  function firstSliceAngle(degrees) {
    if (!Number.isSafeInteger(degrees)) throw new RangeError("Specify the first slice angle in whole degrees.");
    return ((degrees % 360) + 360) % 360;
  }

  function readPieAngle(format) {
    if (format.firstSliceAngle == null) throw new TypeError("Choose a 2-D pie chart.");
    return format.firstSliceAngle;
  }

  function chartLabels(options) {
    if (!options || !Object.keys(options).length || Object.entries(options).some(([key, value]) => {
      if (["showCategoryName", "showValue", "showPercentage"].includes(key)) return typeof value !== "boolean";
      if (key === "position") return !["center", "insideEnd", "insideBase", "outsideEnd", "bestFit", "left", "right", "top", "bottom"].includes(value);
      return !["separator", "numberFormat"].includes(key) || typeof value !== "string" ||
          (key === "numberFormat" && !value.length);
    })) throw new TypeError("Invalid chart data label settings.");
    return {...options};
  }

  function pointMethods(read, write) {
    return {
      getFormat: () => read("format"),
      getExplosion: () => read("explosion"),
      setExplosion(percent) {
        if (!Number.isInteger(percent) || percent < 0 || percent > 400)
          throw new RangeError("Expected whole percent from 0 to 400.");
        write("setExplosion", {percent});
      },
      setDataLabel: labels => write("setLabel", {labels: chartLabels(labels)}),
    };
  }

  function chartSeriesHandles(items, write, pointActions) {
    return items.map(series => {
      const setFill = (format, sourceIndex) => {
        write({seriesIndex: series.index, sourceIndex, ...seriesPaint(format)});
      };
      return Object.freeze({index: series.index, name: series.name, setFormat: format => setFill(format, undefined),
        getPoints: () => series.values.flatMap((value, sourceIndex) => value === null ? [] : [Object.freeze({
          sourceIndex, category: series.categories[sourceIndex] ?? "", value, setFormat: format => setFill(format, sourceIndex),
          ...pointActions(series.index, sourceIndex),
        })])});
    });
  }

  const wordChartRevisions = new Map();
  function wordChart(initial, add) {
    let state = initial;
    const receive = item => { state = item; };
    if (add) queue(add, receive);
    const current = () => {
      if (!state) throw new Error("Sync before reading a newly inserted chart.");
      return state;
    };
    const id = () => current().id;
    return Object.freeze({
      get id() { return id(); },
      get title() { return current().title; },
      get type() { return current().type; },
      get canSetCategoryIcons() { return current().canSetCategoryIcons; },
      getFirstSliceAngle: () => call({op: "wordBodyGetFirstSliceAngle", chart: id()}),
      setFirstSliceAngle(degrees) {
        queue({op: "wordBodySetFirstSliceAngle", get chart() { return id(); }, degrees: firstSliceAngle(degrees)});
      },
      ...categoryIconMethods(() => call({op: "wordBodyGetIcons", chart: id()}),
          () => call({op: "wordBodyChartData", chart: id()}).categories,
          patch => queue({op: "wordBodySetIcon", get chart() { return id(); }, ...patch})),
      getLegendEntries() {
        const chart = id(), revision = wordChartRevisions.get(chart);
        return legendHandles(call({op: "wordBodyLegendEntries", chart}), patch =>
          queue({op: "wordBodyLegendText", ...patch, get chart() {
            if (revision !== wordChartRevisions.get(chart)) throw new Error("Read the legend again after replacing chart data.");
            return chart;
          }}));
      },
      getSeries() {
        const data = this.readData();
        const chart = id(), revision = wordChartRevisions.get(chart);
        function chartId() {
          if (revision !== wordChartRevisions.get(chart)) throw new Error("Read chart series again after replacing data.");
          return chart;
        }
        return chartSeriesHandles(data.series.map((series, index) => ({...series, index, categories: data.categories})),
            patch => queue({op: "wordBodySeriesFill", get chart() { return chartId(); }, ...patch}),
            (seriesIndex, sourceIndex) => {
              const request = (action, patch = {}) => ({op: "wordBodyPoint", get chart() { return chartId(); },
                seriesIndex, sourceIndex, action, ...patch});
              return {...pointMethods(action => call(request(action)), (action, patch) => queue(request(action, patch))),
                setValue(value) {
                  if (!Number.isFinite(value)) throw new TypeError("Specify a finite chart value.");
                  queue(request("setValue", {value}));
                },
              };
            });
      },
      before: () => wordPosition(undefined, id, false),
      after: () => wordPosition(undefined, id, true),
      readData: () => call({op: "wordBodyChartData", chart: id()}),
      setData: data => queue({op: "wordBodySetData", get chart() { return id(); }, ...chartSeriesData(data)}, item => {
        receive(item);
        wordChartRevisions.set(item.id, (wordChartRevisions.get(item.id) ?? 0) + 1);
      }),
      update: options => queue({op: "wordBodyUpdate", get chart() { return id(); }, ...wordChartDisplay(options)}, receive),
    });
  }

  function wordPosition(table, chart, after) {
    // Anchors for new tables and charts become available when earlier queued writes run.
    function request(op, payload) {
      return {op, after, get table() { return table?.(); }, get chart() { return chart?.(); }, ...payload};
    }
    return Object.freeze({
      insertParagraphs(paragraphs) {
        if (!Array.isArray(paragraphs) || paragraphs.some(line => typeof line !== "string"))
          throw new TypeError("Expected paragraph strings.");
        queue(request("wordBodyParagraphs", {paragraphs: [...paragraphs]}));
      },
      insertChart({type, categories, series, ...display}) {
        if (!["columnClustered", "pie"].includes(type)) throw new TypeError("Expected a pie or clustered column chart.");
        const patch = Object.keys(display).length ? wordChartDisplay(display) : {};
        return wordChart(null, request("wordBodyAddChart", {type, ...chartSeriesData({categories, series}), ...patch}));
      },
    });
  }

  /** @returns {WordTable} */
  function tableHandle(rowCount, columnCount, anchor, original) {
    // A handle keeps its row key while queued insertions change physical positions.
    const order = Array.from({length: rowCount}, (_, row) => row);
    const addedRows = new Map(), addedColumns = new Map();
    const columnOrder = Array.from({length: columnCount}, (_, c) => c);
    let nextRow = rowCount, nextColumn = columnCount;
    const mergeOverrides = new Map();
    const slot = (r, c) => order[r] + ":" + columnOrder[c];
    function lookup(row, col) {
      if (mergeOverrides.has(slot(row, col))) return mergeOverrides.get(slot(row, col));
      const key = order[row], column = columnOrder[col];
      if (key === undefined || column === undefined) return null;
      const added = addedRows.get(key)?.get(column);
      if (added) return added;
      if (addedColumns.has(column)) return addedColumns.get(column).get(key) ?? null;
      return original(key, column);
    }
    function resolve(row, col) {
      const cell = lookup(row, col);
      if (!cell?.covered) return cell;
      const vertical = row > 0 && lookup(row - 1, col)?.key === cell.key;
      return {...cell, vertical, covered: vertical || (col > 0 && lookup(row, col - 1)?.key === cell.key)};
    }
    function mergeRect(row, column, height, width, split) {
      check(row, rowCount); check(column, columnCount);
      if (![height,width].every(Number.isSafeInteger) || height < 1 || width < 1 ||
          height > rowCount - row || width > columnCount - column || height * width > 65536)
        throw new RangeError("Invalid Word table rectangle.");
      if (width * height === 1) return;
      const firstRow = order[row], firstCol = columnOrder[column];
      queue({op: split ? "unmergeWordCell" : "mergeWordCells", get id() { return anchor(); },
        get rows() { return rowCount; }, get columns() { return columnCount; },
        get row() { return order.indexOf(firstRow); }, get column() { return columnOrder.indexOf(firstCol); },
        height, width,
      }, added => {
        const r = order.indexOf(firstRow), c = columnOrder.indexOf(firstCol);
        const seen = new Set(), ids = [];
        for (let y = r; y < r + height; ++y) for (let x = c; x < c + width; ++x) {
          const cell = resolve(y, x);
          if (!cell) throw new RangeError("The selection includes an omitted cell.");
          if (!seen.has(cell.key)) {
            for (const id of cell.ids()) ids.push(id);
            seen.add(cell.key);
          }
        }
        const owner = {key: ids[0], ids: () => ids};
        for (let i = 0; i < height * width; ++i) {
          const id = added[i - 1];
          mergeOverrides.set(slot(r + Math.floor(i / width), c + i % width),
              !i ? owner : split ? {key: id, ids: () => [id]} : {...owner, covered: true});
        }
      });
    }
    function remove(column, index) {
      const keys = column ? columnOrder : order;
      check(index, keys.length);
      const key = keys[index];
      queue({op: column ? "deleteWordColumn" : "deleteWordRow", get id() { return anchor(); },
        get rows() { return rowCount; }, get columns() { return columnCount; },
        get index() {
          const at = keys.indexOf(key);
          check(at, keys.length);
          if (keys.length === 1) throw new RangeError("Cannot delete the last row or column.");
          return at;
        }}, () => {
          keys.splice(keys.indexOf(key), 1);
          if (column) --columnCount;
          else --rowCount;
        });
    }
    /** @param {boolean} column @param {string[]} values @param {number=} relative @param {boolean=} after */
    function append(column, values, relative = undefined, after = false) {
      const donor = () => {
        const keys = column ? columnOrder : order;
        const index = relative === undefined ? keys.length - 1 : keys.indexOf(relative);
        check(index, keys.length);
        return index;
      };
      const position = () => relative === undefined ? (column ? columnCount : rowCount) : donor() + Number(after);
      const coveredAt = (row, at) => {
        const left = at > 0 ? lookup(row, at - 1) : null;
        const right = at < columnCount ? lookup(row, at) : null;
        if (!left && !right) return null;
        return left && right && left.key === right.key ? {...left, covered: true} : undefined;
      };
      queue({op: column ? (relative === undefined ? "appendWordColumn" : "insertWordColumn") : relative === undefined ? "appendWordRow" : "insertWordRow",
        get id() { return anchor(); }, get rows() { return rowCount; }, get columns() { return columnCount; }, values,
        get position() { return position(); }, get donor() { return donor(); },
        get templates() {
          const at = position();
          if (!column && at < rowCount && values.some((text, c) => text && resolve(at, c)?.vertical))
            throw new RangeError("Cannot place text inside a continuing vertical merge.");
          if (column && values.some((text, row) => text && coveredAt(row, at) !== undefined))
            throw new RangeError("The new header would fall inside a merged or omitted cell.");
          return Array.from({length: column ? rowCount : columnCount}, (_, i) =>
            resolve(column ? i : donor(), column ? donor() : i)?.ids()[0] ?? null);
        },
      }, ids => {
        if (column) {
          const at = position();
          addedColumns.set(nextColumn, new Map(order.map((key, i) => {
            const covered = coveredAt(i, at);
            return [key, covered === undefined ? {key: ids[i], ids: () => [ids[i]]} : covered];
          })));
          columnOrder.splice(at, 0, nextColumn++);
          ++columnCount;
          return;
        }
        const at = position();
        const cells = ids.map((id, col) => {
          const next = at < rowCount ? resolve(at, col) : null;
          return next?.vertical ? next : {key: id, ids: () => [id]};
        });
        addedRows.set(nextRow, new Map(columnOrder.map((key, i) => [key, cells[i]])));
        order.splice(at, 0, nextRow++);
        ++rowCount;
      });
    }
    function check(index, size) {
      if (!Number.isSafeInteger(index) || index < 0 || index >= size) throw new RangeError("Cell outside this table.");
    }
    function format(cells, patch) {
      if (!patch || Object.keys(patch).some(k => k !== "font" && k !== "fill" && k !== "verticalAlignment"))
        throw new TypeError("Expected a cell font, fill or vertical alignment.");
      const verticalAlignment = patch.verticalAlignment;
      if (verticalAlignment !== undefined && !["top", "center", "bottom"].includes(verticalAlignment))
        throw new TypeError("Expected top, center or bottom for vertical alignment.");
      queue({op: "tableCells", get cells() { return cells.map(cell => cell.ids()); }, fill: patch.fill, verticalAlignment,
        font: patch.font === undefined ? undefined : {...patch.font}});
    }
    function namedColumns(names) {
      if (!Array.isArray(names) || !names.length || names.some(name => typeof name !== "string"))
        throw new TypeError("Supply a nonempty list of column headers.");
      const headers = handle.readMatrix(0, 0, 1, columnCount)[0];
      const indexed = new Map();
      for (const key of names) {
        const name = key.trim();
        const matches = headers.flatMap((text, c) => text !== null && text.trim() === name ? [c] : []);
        if (!name || matches.length !== 1 || indexed.has(matches[0]))
          throw new RangeError("Unknown or ambiguous column header: " + key);
        indexed.set(matches[0], key);
      }
      return indexed;
    }
    function namedValues(record) {
      if (!record || typeof record !== "object" || Array.isArray(record))
        throw new TypeError("Supply a nonempty record keyed by column headers.");
      const fields = namedColumns(Object.keys(record));
      for (const [col, key] of fields) {
        if (typeof record[key] !== "string") throw new TypeError("Expected Word cell text.");
        fields.set(col, record[key]);
      }
      return fields;
    }

    function insertRelative(key, values, after) {
      if (!Array.isArray(values)) {
        const fields = namedValues(values);
        values = Array.from({length: columnCount}, (_, c) => fields.get(c) ?? "");
      }
      if (values.length > columnCount || values.some(v => typeof v !== "string"))
        throw new TypeError("Supply text values within the table width.");
      append(false, [...values], key, after);
    }

    /** @type {WordTable} */
    const handle = Object.freeze({
      before: () => wordPosition(anchor, undefined, false),
      after: () => wordPosition(anchor, undefined, true),
      mergeCells: ({row, column, rowCount: height, columnCount: width}) => mergeRect(row, column, height, width, false),
      getLayout: () => call({op: "wordTableLayout", id: anchor()}),
      get rowCount() { return rowCount; },
      get columnCount() { return columnCount; },
      deleteRow: index => remove(false, index),
      deleteColumn: index => remove(true, index),
      appendColumn({header = ""} = {}) {
        if (typeof header !== "string") throw new TypeError("Expected a text header.");
        append(true, [header]);
      },
      appendRow(values = []) {
        if (!Array.isArray(values) || values.some(v => typeof v !== "string"))
          throw new TypeError("Expected an array of cell texts.");
        append(false, [...values]);
      },
      getColumnByHeader(header) {
        if (typeof header !== "string" || !header.trim()) throw new TypeError("Expected a nonempty column header.");
        const names = this.readMatrix(0, 0, 1, columnCount)[0];
        const matches = names.flatMap((name, i) => name?.trim() === header.trim() ? [i] : []);
        if (matches.length > 1) throw new RangeError("The column header is ambiguous.");
        return matches.length ? this.getColumn(matches[0]) : null;
      },
      getColumn(column) {
        check(column, columnCount);
        const key = columnOrder[column];
        const position = () => {
          const at = columnOrder.indexOf(key);
          check(at, columnCount);
          return at;
        };
        const table = this;
        return Object.freeze({
          get index() { return position(); },
          getWidth: () => table.getLayout().columnWidths[position()],
          insertBefore({header = ""} = {}) {
            if (typeof header !== "string") throw new TypeError("Expected column header text.");
            append(true, [header], key, false);
          },
          insertAfter({header = ""} = {}) {
            if (typeof header !== "string") throw new TypeError("Expected column header text.");
            append(true, [header], key, true);
          },
          setWidth(points) {
            if (!Number.isFinite(points) || points < 0.05 || points > 1584) throw new RangeError("Invalid column width in points.");
            queue({op: "wordColumnWidth", get id() { return anchor(); }, get index() { return position(); }, points,
              get rows() { return rowCount; }, get columns() { return columnCount; }});
          },
          setValues(values, {startRow = 1} = {}) {
            const index = position();
            check(startRow, rowCount);
            if (!Array.isArray(values) || !values.length || values.length > 65536 || values.length > rowCount - startRow)
              throw new RangeError("Values must fit in the existing column.");
            for (let i = 0; i < values.length; ++i) {
              const cell = resolve(startRow + i, index);
              if (!cell || cell.covered) throw new RangeError("Cannot write an omitted or covered cell.");
            }
            table.writeMatrix(startRow, index, values.map(value => [value]));
          },
          setFormat(patch) {
            const cells = new Map();
            const index = position();
            for (let r = 0; r < rowCount; ++r) {
              const cell = resolve(r, index);
              if (cell) cells.set(cell.key, cell);
            }
            format([...cells.values()], patch);
          },
        });
      },
      setAlignment(alignment) {
        if (!["left", "center", "right"].includes(alignment)) throw new TypeError("Invalid table alignment.");
        queue({op: "wordTableAlignment", get id() { return anchor(); }, alignment,
          get rows() { return rowCount; }, get columns() { return columnCount; }});
      },
      setRepeatHeaderRows(count) {
        if (!Number.isSafeInteger(count) || count < 0) throw new RangeError("Invalid header row count.");
        queue({op: "repeatWordHeaders", get id() { return anchor(); }, count,
          get rows() { return rowCount; }, get columns() { return columnCount; }});
      },
      getCell(row, col) {
        check(row, rowCount); check(col, columnCount);
        const cell = resolve(row, col);
        if (!cell) return null;
        const rowKey = order[row], columnKey = columnOrder[col];
        const reference = {ids() {
          if (!order.includes(rowKey) || !columnOrder.includes(columnKey))
            throw new RangeError("The cell's row or column has been deleted.");
          return resolve(order.indexOf(rowKey), columnOrder.indexOf(columnKey)).ids();
        }};
        return Object.freeze({getParagraphs: () => reference.ids().map(paragraph),
          unmerge() {
            let r = order.indexOf(rowKey), c = columnOrder.indexOf(columnKey);
            check(r, rowCount); check(c, columnCount);
            const key = lookup(r, c)?.key;
            while (r && lookup(r - 1, c)?.key === key) --r;
            while (c && lookup(r, c - 1)?.key === key) --c;
            let h = 1, w = 1;
            while (r + h < rowCount && lookup(r + h, c)?.key === key) ++h;
            while (c + w < columnCount && lookup(r, c + w)?.key === key) ++w;
            mergeRect(r, c, h, w, true);
          },
          setFormat: patch => format([reference], patch)});
      },
      findRows(criteria) {
        const fields = [...namedValues(criteria)];
        const matches = [];
        const batchSize = Math.min(256, Math.floor(65536 / fields.length));
        for (let start = 1; start < rowCount; start += batchSize) {
          const matrix = Array.from({length: Math.min(batchSize, rowCount - start)}, (_, n) =>
            fields.map(([c]) => {
              const cell = resolve(start + n, c);
              return cell && !cell.covered ? cell.ids() : null;
            }));
          const values = call({op: "readWordMatrix", matrix});
          values.forEach((line, n) => {
            if (fields.every(([, text], i) => line[i] === text)) matches.push(handle.getRow(start + n));
          });
        }
        return matches;
      },
      getRow(row) {
        check(row, rowCount);
        const key = order[row];
        const rowIndex = () => {
          const at = order.indexOf(key);
          check(at, rowCount);
          return at;
        };
        return Object.freeze({
          get index() { return rowIndex(); },
          insertBefore(values) { insertRelative(key, values, false); },
          insertAfter(values) { insertRelative(key, values, true); },
          getValues(names) {
            const fields = namedColumns(names);
            const position = rowIndex();
            const cells = Array.from(fields.keys(), col => {
              const cell = resolve(position, col);
              return cell && !cell.covered ? cell.ids() : null;
            });
            const [values] = call({op: "readWordMatrix", matrix: [cells]});
            return Object.fromEntries(Array.from(fields.values(), (name, i) => [name, values[i]]));
          },
          setValues(record) {
            const cells = [], texts = [];
            const position = rowIndex();
            for (const [col, value] of namedValues(record)) {
              const cell = resolve(position, col);
              if (!cell || cell.covered) throw new RangeError("Cannot write an omitted or covered cell.");
              cells.push(cell); texts.push(value);
            }
            queue({op: "tableCells", get cells() { return cells.map(cell => cell.ids()); }, texts});
          },
          setFormat(patch) {
            const position = rowIndex();
            const cells = new Map();
            for (let col = 0; col < columnCount; ++col) {
              const cell = resolve(position, col);
              if (cell) cells.set(cell.key, cell);
            }
            format([...cells.values()], patch);
          },
        });
      },
      readMatrix(row = 0, column = 0, rows = rowCount - row, columns = columnCount - column) {
        check(row, rowCount); check(column, columnCount);
        if (!Number.isSafeInteger(rows) || !Number.isSafeInteger(columns) || rows < 1 || columns < 1 ||
            rows > rowCount - row || columns > columnCount - column || rows * columns > 65536)
          throw new RangeError("Read a rectangle of up to 65536 cells within this table.");
        const matrix = Array.from({length: rows}, (_, r) => Array.from({length: columns}, (_, c) => {
          const cell = resolve(row + r, column + c);
          return cell && !cell.covered ? cell.ids() : null;
        }));
        return call({op: "readWordMatrix", matrix});
      },
      writeMatrix(row, col, values) {
        check(row, rowCount); check(col, columnCount);
        const width = values?.[0]?.length;
        if (!Array.isArray(values) || !width || row + values.length > rowCount || col + width > columnCount ||
            values.length * width > 65536) throw new RangeError("Matrix does not fit this table.");
        const cells = new Map();
        const texts = [];
        for (const [r, line] of values.entries()) {
          if (!Array.isArray(line) || line.length !== width) throw new TypeError("Expected a rectangular matrix.");
          for (const [c, text] of line.entries()) {
            const cell = resolve(row + r, col + c);
            if (!cell || cells.has(cell.key) || typeof text !== "string")
              throw new TypeError("Expected text and one matrix value per distinct cell.");
            cells.set(cell.key, cell);
            texts.push(text);
          }
        }
        queue({op: "tableCells", get cells() { return [...cells.values()].map(cell => cell.ids()); }, texts});
      },
    });
    return handle;
  }

  function sync() {
    for (const {edit, at, receive} of pending) {
      try {
        const result = call(edit, true);
        if (receive) receive(result);
      } catch (error) {
        if (at) error.message += "\n" + at.trim();
        throw error;
      }
    }
    pending.length = 0;
  }

  /** @type {OfficeCommands} */
  const commands = Object.freeze({
    getState(names) {
      if (!active || !Array.isArray(names)) throw new TypeError("Specify an array of command names inside run().");
      const states = {};
      let font;
      for (const name of names) {
        if (name === "undo" || name === "redo") {
          states[name] = {enabled: !edited && (name === "undo" ? metadata.canUndo : metadata.canRedo)};
        } else if (name === "bold" || name === "italic" || name === "strike") {
          if (metadata.format === "docx" && !font) {
            font = call({op: "formatState"});
          }
          states[name] = {enabled: !!font?.editable && !exclusive, checked: font ? font[name] : false};
        } else throw new RangeError("Unknown command: " + name);
      }
      return states;
    },
    execute(name) {
      if (name === "undo" || name === "redo") {
        if (!commands.getState([name])[name]?.enabled) throw new Error("History command is unavailable.");
        queue({op: "history", redo: name === "redo"});
      } else {
        if (pending.length) sync();
        const state = commands.getState([name])[name];
        if (!state?.enabled) throw new Error("Command is unavailable.");
        doc.getSelection().setFormat({[name]: state.checked !== true});
      }
    },
  });

  const chapterIds = new WeakMap();
  let chaptersMoved = false;
  function chapter(entry) {
    const scope = includeSubchapters => {
      if (typeof includeSubchapters !== "boolean") throw new TypeError("Expected a boolean includeSubchapters.");
      return {chapter: entry.id, includeSubchapters};
    };
    const handle = Object.freeze({title: entry.title, level: entry.level,
      getParagraphs: ({includeSubchapters = true} = {}) =>
          call({op: "chapterParagraphs", ...scope(includeSubchapters)}).map(paragraph),
      findAll: (needle, {includeSubchapters = true, ...options} = {}) =>
          search(scope(includeSubchapters)).findAll(needle, options),
      replaceAll: (needle, text, {includeSubchapters = true, ...options} = {}) =>
          replace(scope(includeSubchapters), needle, text, options),
      moveBefore(target) {
        if (!chapterIds.has(target)) throw new TypeError("Expected a chapter from this document.");
        queue({op: "moveChapterBefore", from: entry.id, to: chapterIds.get(target)}, () => { chaptersMoved = true; });
      },
    });
    chapterIds.set(handle, entry.id);
    return handle;
  }

  function mentionedWordObjects() {
    return (metadata.mentions || []).map((ref, ordinal) => ref.type === "table" ?
        {type: "table", table: table(call({op: "mentionedWordTable", ordinal}))} :
        {type: "chart", chart: wordChart(call({op: "wordBodyChartById", chart: ref.key}), null)});
  }
  /** @type {WordDocument} */
  const doc = Object.freeze({
    getMentionedObject: () => mentionedWordObjects()[0] ?? null,
    getMentionedObjects: mentionedWordObjects,
    getIconSources: () => call({op: "chartIconSources"}),
    commands,
    body: Object.freeze({...search("body"), getParagraphs: () => (chaptersMoved ? call({op: "bodyIds"}) : metadata.body).map(paragraph),
      readParagraphs({fields = ["text", "editable", "alignment"], offset = 0, limit = metadata.body.length} = {}) {
        if (!Number.isSafeInteger(offset) || offset < 0 || offset > 2147483647 ||
            !Number.isSafeInteger(limit) || limit < 0 || limit > 2147483647)
          throw new RangeError("Invalid paragraph offset or limit.");
        return call({op: "readParagraphs", fields, offset, limit});
      },
      getTables: () => call({op: "tables"}).map(table),
      getCharts: () => call({op: "wordBodyCharts"}).map(item => wordChart(item, null)),
    }),
    sections: Object.freeze(Array.from({length: metadata.sections}, (_, index) => Object.freeze({
      getPageSetup: () => call({op: "getPageSetup", section: index}),
      setPageSetup: setup => queue({op: "setPageSetup", section: index, setup: {...setup}}),
      getHeader: kind => story(index, true, kind),
      getFooter: kind => story(index, false, kind),
    }))),
    /** @param {{resolved?: boolean, scope?: "document"|"page"|"selection", author?: string}=} options */
    getComments(options = {}) {
      if (!options || typeof options !== "object" || Array.isArray(options) ||
          Object.keys(options).some(key => !["scope", "author", "resolved"].includes(key)))
        throw new TypeError("Use scope, author or resolved to filter comments.");
      const {scope = "document", author, resolved} = options;
      if (!["document", "page", "selection"].includes(scope)) throw new TypeError("Unknown comment scope.");
      if (author !== undefined && typeof author !== "string") throw new TypeError("Expected an author name.");
      if (resolved !== undefined && typeof resolved !== "boolean") throw new TypeError("Expected a boolean resolved filter.");
      const point = endpoint => Object.freeze({...endpoint, paragraph: paragraph(endpoint.paragraphId)});
      return call({op: "comments", scope, author, resolved}).map(thread => Object.freeze({...thread, ...commentHandle(() => thread.id),
        anchor: thread.anchor && Object.freeze({start: point(thread.anchor.start), end: point(thread.anchor.end)}),
        replies: Object.freeze(thread.replies.map(reply => Object.freeze({...reply,
          setText(text) {
            if (typeof text !== "string" || !text.trim()) throw new TypeError("Supply nonempty reply text.");
            queue({op: "setCommentReplyText", id: thread.id, replyId: reply.id, text});
          },
          delete() { queue({op: "deleteCommentReply", id: thread.id, replyId: reply.id}); },
        }))),
        setResolved(value) {
          if (typeof value !== "boolean") throw new TypeError("Expected a boolean resolution.");
          queue({op: "resolveComment", id: thread.id, resolved: value});
        },
      }));
    },
    getStatistics({includeNotes = false} = {}) {
      if (typeof includeNotes !== "boolean") throw new TypeError("Expected a boolean includeNotes option.");
      return Object.freeze(call({op: "wordStatistics", includeNotes}));
    },
    getFootnotes: () => wordNotes("footnote"),
    getEndnotes: () => wordNotes("endnote"),
    getFormFields: () => call({op: "formFields"}).map(field => Object.freeze({...field,
      setValue(value) {
        if (typeof value !== "string" && typeof value !== "boolean") throw new TypeError("Expected a field value.");
        queue({op: "setFormField", id: field.id, value});
      },
    })),
    getRevisions: () => call({op: "revisions"}).map(item => Object.freeze({...item,
      accept: () => queue({op: "reviewRevision", id: item.id, type: item.type, accept: true}),
      reject: () => queue({op: "reviewRevision", id: item.id, type: item.type, accept: false}),
      paragraph: item.paragraphId === null ? null : paragraph(item.paragraphId),
    })),
    getBookmarks: () => call({op: "bookmarks"}).map(wordBookmark),
    getChapters: () => call({op: "chapters"}).map(chapter),
    getParagraphStyle: id => call({op: "paragraphStyle", style: id}),
    getCharacterStyles: () => call({op: "characterStyles"}),
    getParagraphStyles: () => call({op: "paragraphStyles"}),
    updateTableOfContents: ({mode = "all"} = {}) => queue({op: "refreshToc", mode}),
    createDraft(paragraphs) { queue({op: "createDraft", paragraphs: draftParagraphs(paragraphs)}); },
    insertTable(rows, columns, options) { return queueTable("insertTableAtSelection", {}, rows, columns, options); },
    getCurrentTable: currentTable,
    getCurrentTableRow() {
      if (capturedTableRow === undefined) {
        currentTable();
        capturedTableRow ??= null;
      }
      return capturedTableRow;
    },
    getCurrentLine() { return metadata.line ? range(metadata.line) : null; },
    getTitleParagraph() { return metadata.title === undefined ? null : paragraph(metadata.title); },
    getCurrentParagraph() { return metadata.hasSelection ? paragraph(selection) : null; },
    getHeadings(level = 0) { return call({op: "headings", level}).map(paragraph); },
    getCurrentPage() {
      return Object.freeze({...search("page"), number: metadata.page,
        sectionIndex: metadata.section, getRanges: () => call({op: "page"}).map(range)});
    },
    getSelection() {
      return range({id: selection, ...call({op: "selection"})});
    },
    sync,
  });

  function writeExcelMatrix(op, target, matrix) {
    if (!Array.isArray(matrix)) throw new TypeError("Expected a rectangular matrix.");
    const copy = Array.from(matrix, row => {
      if (!Array.isArray(row)) throw new TypeError("Expected a row array.");
      return Array.from(row, v => {
        if (op === "sheetFormulas" ? typeof v === "string" && v.startsWith("=") :
            v === null || typeof v === "string" || typeof v === "boolean" || Number.isFinite(v)) return v;
        throw new TypeError("Invalid cell value.");
      });
    });
    queue({op, ...target, matrix: copy});
  }

  const excelRanges = new WeakMap();
  let nextSheetIndex = metadata.sheetCount;
  let tableRevision = 0;

  function excelColumn(layout, name) {
    if (typeof name !== "string" || !name.length) throw new TypeError("Expected a column header.");
    const fold = text => text.normalize("NFC").toLowerCase();
    const columns = layout.columns.filter(column => fold(column.name) === fold(name));
    if (columns.length !== 1) throw new RangeError(columns.length ? "Ambiguous header: " + name : "Unknown header: " + name);
    return columns[0];
  }

  const tableSources = new WeakMap();

  function indexTable(source, keys, columns, {matchCase = true, ignoreBlankKeys = true}) {
    if (!Array.isArray(keys) || !keys.length || !Array.isArray(columns) ||
        typeof matchCase !== "boolean" || typeof ignoreBlankKeys !== "boolean")
      throw new TypeError("Supply key columns and valid comparison options.");
    const names = [...keys, ...columns];
    const projection = source.project(names);
    const groups = new Map();
    let cursor = null;
    do {
      const page = projection(cursor);
      for (const {rowNumber, values} of page.rows) {
        const key = values.slice(0, keys.length);
        if (ignoreBlankKeys && key.some(v => v === null || v === "")) continue;
        const token = JSON.stringify(key.map(v => typeof v === "string" && !matchCase ? v.toLowerCase() : v));
        let group = groups.get(token);
        if (!group) {
          group = {key, rows: [], values: values.slice(keys.length)};
          groups.set(token, group);
        }
        group.rows.push(rowNumber);
      }
      cursor = page.nextCursor;
    } while (cursor !== null);
    return groups;
  }

  function resultPages(items) {
    return Object.freeze({
      readPage({limit = 100, cursor = null} = {}) {
        if (!active) throw new Error("Document objects require an active run callback.");
        const start = cursor ?? 0;
        if (!Number.isSafeInteger(start) || start < 0 || start > items.length ||
            !Number.isSafeInteger(limit) || limit < 1 || limit > 4096) throw new RangeError("Invalid result page.");
        const end = Math.min(items.length, start + limit);
        return {rows: items.slice(start, end), nextCursor: end < items.length ? end : null};
      },
    });
  }

  function compareTables(source, other, options) {
    const reference = tableSources.get(other);
    if (!reference) throw new TypeError("Select a workbook table or a table from the referenced workbook.");
    const {keys} = options;
    if (!Array.isArray(keys) || !keys.length) throw new TypeError("Supply key columns.");
    const layout = source.current();
    const keyIndices = new Set(keys.map(name => excelColumn(layout, name).index));
    const columns = options.columns === undefined ?
      layout.columns.filter(col => !keyIndices.has(col.index)).map(col => col.name) : options.columns;
    const current = indexTable(source, keys, columns, options);
    const previous = indexTable(reference, keys, columns, options);
    const changes = [];
    function compare(after, before) {
      const key = (after ?? before).key;
      if (after?.rows.length > 1 || before?.rows.length > 1) {
        changes.push({kind: "duplicate", key, currentRows: after?.rows ?? [], referenceRows: before?.rows ?? []});
      } else if (!before) {
        changes.push({kind: "added", key, currentRow: after.rows[0]});
      } else if (!after) {
        changes.push({kind: "removed", key, referenceRow: before.rows[0]});
      } else {
        const fields = [];
        for (let i = 0; i < columns.length; ++i) {
          if (before.values[i] !== after.values[i])
            fields.push({column: columns[i], before: before.values[i], after: after.values[i]});
        }
        if (fields.length) changes.push({kind: "changed", key, currentRow: after.rows[0], referenceRow: before.rows[0], fields});
      }
    }
    for (const [token, group] of current) compare(group, previous.get(token));
    for (const [token, group] of previous) if (!current.has(token)) compare(undefined, group);
    return resultPages(changes);
  }

  function tableKeyColumns(key) {
    if (typeof key === "string" && key) return {column: key};
    if (Array.isArray(key) && key.length && key.every(name => typeof name === "string" && name))
      return {columns: [...key]};
    throw new TypeError("Supply a column name or a nonempty list of column names.");
  }

  function tableRecords(records) {
    if (!Array.isArray(records) || !records.length || records.some(r => !r || typeof r !== "object" ||
        Array.isArray(r) || Object.values(r).some(v => v !== null && typeof v !== "boolean" &&
            typeof v !== "string" && !Number.isFinite(v)))) throw new TypeError("Supply records of Excel cell values.");
    return records.map(record => ({...record}));
  }

  function rowEditResult(edit) {
    let counts;
    const read = () => {
      if (!counts) throw new Error("Call sync() before reading row counts.");
      return counts;
    };
    queue(edit, value => { counts = value; });
    return Object.freeze({get matched() { return read().matched; }, get modified() { return read().modified; }});
  }

  function excelRows(sheet, layout, conditions = [], visibleRows = false, current = () => layout) {
    function query(column, metrics, groupColumn) {
      return call({op: "excelQuery", sheet, address: layout.data ?? layout.address, empty: layout.data === null,
        conditions, visibleRows, valueColumn: excelColumn(layout, column).index, metrics, groupColumn});
    }
    function editRows(op, names, payload) {
      if (!Array.isArray(names) || !names.length) throw new TypeError("Select at least one named column.");
      const columns = names.map(name => excelColumn(layout, name).index);
      if (new Set(columns).size !== columns.length) throw new RangeError("Select each column once.");
      return rowEditResult({op, sheet, conditions, visibleRows, columns, ...payload,
        get address() { const target = current(); return target.data ?? target.address; },
        get empty() { return current().data === null; }});
    }
    return Object.freeze({
      /** @param {ExcelCrossTabOptions} options */
      crossTab({rows, columns, metric = "rowCount", value}) {
        if ((metric !== "rowCount" && metric !== "sum") || (metric === "sum") !== (value !== undefined))
          throw new TypeError("Use rowCount, or sum with a named value column.");
        const target = current();
        const row = excelColumn(target, rows);
        return call({op: "excelCrossTab", sheet, address: target.data ?? target.address, empty: target.data === null,
          conditions, visibleRows, rowName: row.name, rowColumn: row.index, groupColumn: excelColumn(target, columns).index,
          metric, valueColumn: value === undefined ? undefined : excelColumn(target, value).index});
      },
      selectColumns(names) {
        if (!Array.isArray(names) || !names.length) throw new TypeError("Select at least one named column.");
        const columns = names.map(name => excelColumn(layout, name).index);
        return Object.freeze({
          readPage({limit = Math.min(256, Math.floor(65536 / columns.length)), cursor = null} = {}) {
            if (!Number.isSafeInteger(limit) || limit < 1 || limit * columns.length > 65536 ||
                (cursor !== null && (!Number.isSafeInteger(cursor) || cursor < 1)))
              throw new RangeError("Invalid Excel page limit or cursor.");
            return call({op: "excelReadPage", sheet, address: layout.data ?? layout.address,
              empty: layout.data === null, columns, conditions, visibleRows, limit, cursor});
          },
        });
      },
      fillFormula(column, formula, {origin}) {
        if (typeof origin !== "string" || typeof formula !== "string" || !formula.startsWith("="))
          throw new TypeError("Specify an A1 formula origin and a formula starting with '='.");
        return editRows("excelRowFormula", [column], {origin, formula});
      },
      setFormat(names, format) { return editRows("sheetRowFormat", names, {format: {...format}}); },
      setValues(record) {
        if (!record || typeof record !== "object" || Array.isArray(record)) throw new TypeError("Specify values by column name.");
        const names = Object.keys(record), values = names.map(name => record[name]);
        if (values.some(v => v !== null && typeof v !== "string" && typeof v !== "boolean" && !Number.isFinite(v)))
          throw new TypeError("Expected literal Excel cell values.");
        return editRows("sheetRowValues", names, {values});
      },
      where(condition) {
        const filter = {column: excelColumn(layout, condition.column).index, op: condition.op ?? "eq", value: condition.value};
        return excelRows(sheet, layout, [...conditions, filter], visibleRows, current);
      },
      summarize: (column, metrics = ["sum", "average", "count", "rowCount"]) => query(column, metrics, undefined),
      groupBy: (key, column, metrics = ["sum", "rowCount"]) => query(column, metrics, excelColumn(layout, key).index),
    });
  }

  // Physical snapshot IDs stay fixed. The order arrays describe the package after
  // earlier operations and translate handles to the indices expected by OOXML.
  const sheetOrder = Array.from({length: metadata.sheetCount || 0}, (_, i) => i);
  const slideOrder = (metadata.slides || []).map(s => s.index);
  const insertedAfter = new Map();
  function tabs(entries, order) {
    const byId = new Map(entries.map(entry => [entry.index, entry]));
    return order.filter(id => byId.has(id)).map(id => byId.get(id));
  }
  function tabEdit(kind, entry, slides, value) {
    const order = slides ? slideOrder : sheetOrder;
    queue({op: "tabEdit", slides, kind, value, snapshotId: entry.index, get alreadyHidden() { return !!entry.hidden; }, get index() { return order.indexOf(entry.index); },
      get destination() {
        if (kind !== "move") return undefined;
        const visible = slides ? order : tabs(metadata.sheets.filter(s => !s.hidden), order).map(s => s.index);
        if (!Number.isSafeInteger(value) || value < 1 || value > visible.length)
          throw new RangeError("Invalid tab position.");
        return order.indexOf(visible[value - 1]);
      },
    }, () => {
      if (kind === "rename") entry.name = value;
      if (kind === "hidden") entry.hidden = value;
      if (kind === "move") {
        if (slides) insertedAfter.clear();
        const visible = slides ? order : tabs(metadata.sheets.filter(s => !s.hidden), order).map(s => s.index);
        const destination = order.indexOf(visible[value - 1]);
        order.splice(order.indexOf(entry.index), 1);
        order.splice(destination, 0, entry.index);
      }
    });
  }

  function chartPatch(options, adding) {
    if (!options || typeof options !== "object" || Array.isArray(options) ||
        Object.keys(options).some(k => !["title", "type", "placement", "legend", "dataLabels", "categoryAxis", "valueAxis"].includes(k) && !(adding && k === "source")))
      throw new TypeError("Expected worksheet chart options.");
    const patch = {};
    if ("title" in options) {
      if (typeof options.title !== "string") throw new TypeError("Expected a chart title.");
      patch.title = options.title;
    }
    if (adding || "type" in options) {
      if (!["columnClustered", "columnStacked", "pie"].includes(options.type)) throw new TypeError("Unsupported chart type.");
      patch.type = options.type;
    }
    if ("placement" in options) {
      const where = options.placement;
      if (!where || typeof where.from !== "string" || typeof where.to !== "string")
        throw new TypeError("Expected from and to cell addresses for chart placement.");
      patch.placement = {from: where.from, to: where.to};
    }
    if ("categoryAxis" in options) {
      const axis = options.categoryAxis;
      if (!axis || !Object.keys(axis).length || Object.keys(axis).some(k => !["labelRotation", "labelInterval"].includes(k)) ||
          ("labelRotation" in axis && (!Number.isInteger(axis.labelRotation) || Math.abs(axis.labelRotation) > 90)) ||
          ("labelInterval" in axis && axis.labelInterval !== null &&
           (!Number.isInteger(axis.labelInterval) || axis.labelInterval < 1 || axis.labelInterval > 2147483647)))
        throw new TypeError("Expected a rotation from -90 to 90, or a positive whole label interval (null for automatic).");
      patch.categoryAxis = {...axis};
    }
    if ("valueAxis" in options) {
      const axis = options.valueAxis;
      if (!axis || !Object.keys(axis).length ||
          Object.entries(axis).some(([k,v]) => !["minimum", "maximum", "majorUnit"].includes(k) ||
              (v !== null && (!Number.isFinite(v) || (k === "majorUnit" && v <= 0)))) ||
          (axis.minimum != null && axis.maximum != null && axis.minimum >= axis.maximum))
        throw new TypeError("Expected increasing numeric bounds and a positive major unit, or null for automatic.");
      patch.valueAxis = {...axis};
    }
    if ("legend" in options) {
      const legend = options.legend;
      if (!legend || typeof legend !== "object" || !Object.keys(legend).length ||
          Object.keys(legend).some(k => !["position", "visible"].includes(k)) ||
          ("visible" in legend && typeof legend.visible !== "boolean") ||
          ("position" in legend && (!["left", "right", "top", "bottom", "topRight"].includes(legend.position) || legend.visible === false)))
        throw new TypeError("Supply a legend position or visibility.");
      patch.legend = {...legend};
    }
    if ("dataLabels" in options) patch.dataLabels = chartLabels(options.dataLabels);
    if (!Object.keys(patch).length) throw new TypeError("Supply at least one chart property.");
    return patch;
  }

  function chartSource(range) {
    const source = excelRanges.get(range);
    if (!source) throw new TypeError("Use a source range from this workbook.");
    return {sourceSheet: source.sheet, sourceAddress: source.address};
  }

  const sheetChartSourceRevisions = new Map();
  function sheetChart(sheet, initial, add) {
    let state = initial;
    const receive = item => { state = item; };
    if (add) queue(add, receive);
    const current = () => {
      if (!state) throw new Error("Sync before reading a new chart.");
      return state;
    };
    const edit = patch => queue({op: "sheetEditChart", sheet, get id() { return current().id; }, ...patch}, receive);
    return Object.freeze({
      get id() { return current().id; },
      get title() { return current().title; },
      get type() { return current().type; },
      get source() { const value = current().source; return value && Object.freeze({...value}); },
      get placement() { const value = current().placement; return value && Object.freeze({...value}); },
      get canSetCategoryIcons() { return current().canSetCategoryIcons; },
      ...categoryIconMethods(() => call({op: "sheetChartGetIcons", sheet, id: current().id}),
          () => call({op: "sheetChartData", sheet, id: current().id})[0]?.categories,
          patch => queue({op: "sheetChartSetIcon", sheet, get id() { return current().id; }, ...patch})),
      readData: () => call({op: "sheetChartData", sheet, id: current().id}),
      getLegendEntries: () => legendHandles(call({op: "sheetLegendEntries", sheet, id: current().id}),
        legendText => queue({op: "sheetEditChart", sheet, id: current().id, legendText})),
      getFormat: () => call({op: "sheetChartFormat", sheet, id: current().id}),
      getFirstSliceAngle: () => readPieAngle(call({op: "sheetChartFormat", sheet, id: current().id})),
      setFirstSliceAngle: degrees => edit({firstSliceAngle: firstSliceAngle(degrees)}),
      getSeries: () => call({op: "sheetChartSeries", sheet, id: current().id}).map(({id, name}) => {
        const chartId = current().id, key = sheet + ":" + chartId;
        const revision = sheetChartSourceRevisions.get(key);
        function request(op, patch) {
          return {op, sheet, get id() {
            if (revision !== sheetChartSourceRevisions.get(key)) throw new Error("Read chart series again after rebinding the source.");
            return chartId;
          }, seriesId: id, ...patch};
        }
        const read = op => call(request(op, {}));
        const paint = (format, sourceIndex) => {
          queue(request("sheetEditChart", {seriesFormat: {id, ...seriesPaint(format), sourceIndex}}), receive);
        };
        return Object.freeze({
          id, name, getFormat: () => read("sheetSeriesFormat"), setFormat: format => paint(format, undefined),
          getPoints: () => read("sheetSeriesPoints").map(point => {
            const target = (action, patch = {}) => request("sheetPoint", {sourceIndex: point.sourceIndex, action, ...patch});
            return Object.freeze({...point, setFormat: format => paint(format, point.sourceIndex),
              ...pointMethods(action => call(target(action)), (action, patch) => queue(target(action, patch)))});
          }),
        });
      }),
      setSource(range) {
        queue({op: "sheetEditChart", sheet, get id() { return current().id; }, ...chartSource(range)}, item => {
          receive(item);
          const key = sheet + ":" + item.id;
          sheetChartSourceRevisions.set(key, (sheetChartSourceRevisions.get(key) ?? 0) + 1);
        });
      },
      update: options => edit(chartPatch(options, false)),
    });
  }

  /** @returns {ExcelWorksheet} */
  function worksheet(entry) {
    const index = entry.index;
    const layouts = () => call({op: "excelTables", sheet: index});
    function tableHandleForSheet(table, initial) {
      const target = {sheet: index, table};
      let layout = initial;
      let revision = tableRevision;
      const current = () => {
        if (!layout || revision !== tableRevision) {
          layout = layouts().find(item => item.name === table);
          if (!layout) throw new RangeError("The table is unavailable.");
          revision = tableRevision;
        }
        return layout;
      };
      const rows = () => excelRows(index, current(), [], false, current);
      const rangeAt = address => address === null ? null : worksheet(entry).getRange(address);
      const source = {current, project(names) {
        const layout = current();
        const headers = names.map(name => excelColumn(layout, name).name);
        if (new Set(headers).size !== headers.length) throw new RangeError("Select distinct key and value columns.");
        const projection = excelRows(index, layout).selectColumns(headers);
        const limit = Math.min(4096, Math.floor(65536 / names.length));
        return cursor => projection.readPage({limit, cursor});
      }};
      const handle = Object.freeze({
        findDuplicateKeys(keys, options = {}) {
          const duplicates = [];
          for (const {key, rows: rowNumbers} of indexTable(source, keys, [], options).values())
            if (rowNumbers.length > 1) duplicates.push({key, rowNumbers});
          return resultPages(duplicates);
        },
        compareByKey: (reference, options) => compareTables(source, reference, options),
        name: table,
        get address() { return current().address; },
        get columnNames() { return Object.freeze(current().columns.map(col => col.name)); },
        getColumn: name => rangeAt(excelColumn(current(), name).address),
        visibleRows: () => excelRows(index, current(), [], true, current),
        getFilters: () => call({op: "tableFilters", ...target}),
        getSort: () => call({op: "tableSortState", ...target}),
        getHeaderRange: () => rangeAt(current().header),
        getTotalsRange: () => rangeAt(current().totals),
        getStyleOptions: () => Object.freeze({...current().style}),
        setStyleOptions(style) { queue({op: "tableAppearance", ...target, style: {...style}}, () => ++tableRevision); },
        getDataRange: () => rangeAt(current().data),
        where: condition => rows().where(condition),
        groupBy: (key, col, metrics) => rows().groupBy(key, col, metrics),
        crossTab: options => rows().crossTab(options),
        summarize: (col, metrics) => rows().summarize(col, metrics),
        selectColumns: names => rows().selectColumns(names),
        updateRowsByKey(keyColumn, records) {
          return rowEditResult({op: "tableUpdateByKey", ...target, ...tableKeyColumns(keyColumn), records: tableRecords(records)});
        },
        upsertRowsByKey(keyColumn, records) {
          let counts;
          const read = () => {
            if (!counts) throw new Error("Call sync() before reading row counts.");
            return counts;
          };
          queue({op: "tableUpsertByKey", ...target, ...tableKeyColumns(keyColumn), records: tableRecords(records)}, result => {
            counts = result;
            if (result.inserted) ++tableRevision;
          });
          return Object.freeze({get inserted() { return read().inserted; }, get modified() { return read().modified; },
            get unchanged() { return read().unchanged; }});
        },
        appendRows(records) {
          queue({op: "tableAppend", ...target, records: tableRecords(records)}, () => ++tableRevision);
        },
        setFilterValues(column, values) {
          if (!Array.isArray(values) || !values.length || values.some(v => typeof v !== "string"))
            throw new TypeError("Supply a nonempty array of display strings.");
          queue({op: "tableFilter", ...target, column, values: [...values]});
        },
        setCustomFilter(column, criterion) {
          const compound = "conditions" in criterion;
          const logic = compound ? criterion.logic : "and";
          const terms = compound ? criterion.conditions : [criterion];
          if (compound && (!["and", "or"].includes(logic) || !Array.isArray(terms) || terms.length !== 2))
            throw new TypeError("Supply two comparisons joined by AND or OR.");
          const conditions = terms.map(({op, value}) => {
            if (!["eq", "ne", "lt", "lte", "gt", "gte", "contains"].includes(op) ||
                !(typeof value === "string" || Number.isFinite(value)) || (op === "contains" && typeof value !== "string"))
              throw new TypeError("Supply a comparison and a text or finite numeric value.");
            return {op, value};
          });
          queue({op: "tableCustomFilter", ...target, column, logic, conditions});
        },
        setTopBottomFilter(column, {direction, count, percent = false}) {
          if (!["top", "bottom"].includes(direction) || typeof percent !== "boolean" ||
              !Number.isInteger(count) || count < 1 || count > (percent ? 100 : 500))
            throw new RangeError("Choose top or bottom and 1–500 items or 1–100 percent.");
          queue({op: "tableTopBottomFilter", ...target, column, direction, count, percent});
        },
        setColorFilter(column, {by, color}) {
          if (!["fill", "font"].includes(by) || typeof color !== "string" || !/^#[0-9a-f]{6}$/i.test(color))
            throw new TypeError("Choose fill or font and supply a #RRGGBB color.");
          queue({op: "tableColorFilter", ...target, column, by, color});
        },
        reapplyFilters: () => queue({op: "tableReapplyFilters", ...target}),
        clearFilter: column => queue({op: "tableClearFilter", ...target, column}),
        sortBy: keys => queue({op: "tableSort", ...target, keys: keys.map(key => ({...key}))}),
        reapplySort: () => queue({op: "tableReapplySort", ...target}),
      });
      tableSources.set(handle, source);
      return handle;
    }
    return Object.freeze({
      get name() { return entry.name; },
      rename: name => tabEdit("rename", entry, false, name),
      moveTo: position => tabEdit("move", entry, false, position),
      setHidden: hidden => tabEdit("hidden", entry, false, hidden),
      getCharts: () => call({op: "sheetCharts", sheet: index}).map(item => sheetChart(index, item, null)),
      addChart(options) {
        const patch = chartPatch(options, true);
        return sheetChart(index, null, {op: "sheetAddChart", sheet: index, ...patch, ...chartSource(options.source)});
      },
      getAutoFilter() {
        const item = call({op: "sheetAutoFilter", sheet: index});
        if (!item) return null;
        const target = {sheet: index, address: item.address};
        return Object.freeze({...item,
          setFilterValues(column, values) {
            if (!Array.isArray(values) || !values.length || values.some(v => typeof v !== "string"))
              throw new TypeError("Specify display strings for filter values.");
            queue({op: "setSheetFilterValues", ...target, column, values: [...values]});
          },
          clearFilter: column => queue({op: "clearSheetFilter", ...target, column}),
        });
      },
      getFreezePanes: () => call({op: "sheetFreeze", sheet: index}),
      setFreezePanes({rows, columns}) {
        if (!Number.isInteger(rows) || rows < 0 || rows >= 1048576 ||
            !Number.isInteger(columns) || columns < 0 || columns >= 16384)
          throw new RangeError("Supply frozen row and column counts, leaving at least one scrollable cell.");
        queue({op:"setSheetFreeze", sheet:index, rows, columns});
      },
      getView: () => call({op: "sheetView", sheet: index}),
      setView(view) {
        if (!view || typeof view !== "object" || !Object.keys(view).length ||
            Object.keys(view).some(key => !["mode", "showGridLines"].includes(key)) ||
            ("mode" in view && !["normal", "pageLayout", "pageBreakPreview"].includes(view.mode)) ||
            ("showGridLines" in view && typeof view.showGridLines !== "boolean"))
          throw new TypeError("Supply a worksheet view mode or a boolean showGridLines.");
        queue({op: "setSheetView", sheet: index, view: {...view}});
      },
      setTabColor: color => tabEdit("color", entry, false, color),
      recalculate: () => queue({op: "recalculate", sheet: index}),
      getOutlineGroups: () => call({op: "outlineGroups", sheet: index}).map(group => Object.freeze({...group,
        setCollapsed(collapsed) {
          if (typeof collapsed !== "boolean") throw new TypeError("Expected a boolean collapsed state.");
          queue({op: "setOutline", sheet: index, axis: group.axis, summary: group.summary, collapsed});
        },
      })),
      getNamedRanges: () => call({op: "namedRanges", sheet: index}),
      getNamedRange(name) {
        if (typeof name !== "string" || !name.length) throw new TypeError("Expected a defined name.");
        const target = call({op: "namedRange", sheet: index, name});
        if (target === null) return null;
        return worksheet(metadata.sheets.find(s => s.index === target.sheet)).getRange(target.address);
      },
      getPivotTables: () => call({op: "pivots", sheet: index}).map(({id, name, address}) => Object.freeze({
        setFilterItems(field, items) {
          if (typeof field !== "string" || !field || !Array.isArray(items) || !items.length ||
              items.some(label => typeof label !== "string") || new Set(items).size !== items.length)
            throw new TypeError("Specify a filter field and unique item labels.");
          queue({op: "setPivotFilter", sheet: index, id, field, items: [...items]});
        },
        name, address, getFields: () => call({op: "pivotFields", sheet: index, id}), refresh: () => queue({op: "refreshPivot", sheet: index, id}),
      })),
      getTable(name) {
        if (typeof name !== "string") throw new TypeError("Expected a table name.");
        const target = this.getTables().find(table => table.name.toLowerCase() === name.toLowerCase());
        if (!target) throw new RangeError("Unknown table: " + name);
        return target;
      },
      getTables: () => layouts().map(initial => tableHandleForSheet(initial.name, initial)),
      addTable(range, {name, hasHeaders = true}) {
        const source = excelRanges.get(range);
        if (!source || source.sheet !== index || typeof name !== "string" || !name.length || typeof hasHeaders !== "boolean")
          throw new TypeError("Supply a range on this worksheet, a table name and a boolean header option.");
        queue({op: "sheetAddTable", ...source, name, hasHeaders}, () => ++tableRevision);
        return tableHandleForSheet(name, undefined);
      },
      writeMatrix(address, values) { writeExcelMatrix("sheetMatrix", {sheet: index, address}, values); },
      getUsedRange({contentsOnly = false} = {}) {
        if (typeof contentsOnly !== "boolean") throw new TypeError("Expected a boolean contentsOnly option.");
        const address = call({op: "sheetUsedRange", sheet: index, contentsOnly});
        return address === null ? null : this.getRange(address);
      },
      getRange(address) {
        const target = {sheet: index, address};
        const headers = headerRow => {
          if (headerRow !== undefined && !Number.isInteger(headerRow)) throw new TypeError("Expected a worksheet row number.");
          return call({op: "excelHeaders", ...target, headerRow});
        };
        /** @param {Parameters<ExcelRange["readPage"]>[0]} options */
        function readPage({fields, limit, cursor = null} = {}, visibleOnly = false) {
          if ((limit !== undefined && (!Number.isSafeInteger(limit) || limit < 1 || limit > 65536)) ||
              (cursor !== null && (!Number.isSafeInteger(cursor) || cursor < 1 || cursor > 1048576)))
            throw new RangeError("Invalid Excel page limit or cursor.");
          return call({op: "sheetReadPage", ...target, fields: fields ?? ["values"], limit, cursor, visibleOnly});
        }
        const range = Object.freeze({
          address, get worksheetName() { return entry.name; },
          setRowHeight: size => queue({op: "sizeTrack", ...target, row: true, size}),
          setColumnWidth: size => queue({op: "sizeTrack", ...target, row: false, size}),
          getColumnByHeader: (name, headerRow) => {
            const column = excelColumn(headers(headerRow), name);
            return column.address === null ? null : this.getRange(column.address);
          },
          where: condition => excelRows(index, headers(undefined)).where(condition),
          selectColumns: names => excelRows(index, headers(undefined)).selectColumns(names),
          visibleOnly: () => Object.freeze({
            readPage: options => readPage(options, true),
            summarize: (metrics = ["sum", "average", "count"]) =>
                call({op: "sheetSummary", ...target, metrics, visibleOnly: true}),
          }),
          fillBlanks(value, {visibleOnly = false} = {}) {
            if (!(typeof value === "boolean" || Number.isFinite(value) || (typeof value === "string" && value.length)) ||
                typeof visibleOnly !== "boolean") throw new TypeError("Supply a nonempty literal and a boolean visibility option.");
            let filled;
            queue({op: "sheetFillBlanks", ...target, value, visibleOnly}, count => { filled = count; });
            return Object.freeze({get filled() {
              if (filled === undefined) throw new Error("Sync before reading the filled count.");
              return filled;
            }});
          },
          clearContents({kind = "constants"} = {}) {
            if (kind !== "constants") throw new RangeError("Expected clearContents kind constants.");
            queue({op: "excelClearConstants", ...target});
          },
          crossTab: options => excelRows(index, headers(undefined)).crossTab(options),
          groupBy: (key, column, metrics) => excelRows(index, headers(undefined)).groupBy(key, column, metrics),
          getCurrentRegion: () => this.getRange(call({op: "excelCurrentRegion", ...target})),
          getSuggestedAggregateRange: () => {
            const source = call({op: "excelAggregateRange", ...target});
            return source === null ? null : this.getRange(source);
          },
          adjustDecimalPlaces(delta) {
            if (!Number.isSafeInteger(delta) || Math.abs(delta) > 30) throw new RangeError("Specify an integer delta from -30 to 30.");
            let counts;
            const read = () => {
              if (!counts) throw new Error("Call sync() before reading the decimal adjustment result.");
              return counts;
            };
            queue({op: "excelDecimals", ...target, delta}, result => { counts = result; });
            return Object.freeze({get modified() { return read().modified; }, get skipped() { return read().skipped; }});
          },
          getFormat: () => call({op: "excelFormat", ...target}),
          getMergedAreas: () => call({op: "excelMergedAreas", ...target}),
          addConditionalFormat(rule) {
            if (!rule || !["cellIs", "duplicateValues"].includes(rule.type) || !rule.format ||
                (!rule.format.fill && !rule.format.color)) throw new TypeError("Supply a conditional rule and its format.");
            queue({op: "sheetAddConditional", ...target, type: rule.type, operator: rule.operator,
              value: rule.value, fill: rule.format.fill, color: rule.format.color});
          },
          getConditionalFormats: () => call({op: "excelConditionalFormats", ...target}),
          getHyperlinks: () => call({op: "excelHyperlinks", ...target}),
          setHyperlink(link) {
            if (!link || Object.keys(link).length !== 1 || !("location" in link || "url" in link))
              throw new TypeError("Specify a worksheet location or URL.");
            queue({op: "sheetSetHyperlink", ...target, location: link.location, url: link.url});
          },
          clearHyperlink: () => queue({op: "sheetClearHyperlink", ...target}),
          autoFitRows({maxHeight = 409.5} = {}) {
            if (!Number.isFinite(maxHeight) || maxHeight <= 0 || maxHeight > 409.5) throw new RangeError("Invalid maximum row height.");
            queue({op: "autoFitRows", ...target, maxHeight});
          },
          addNote(text, {author = "crOffice"} = {}) {
            if (typeof text !== "string") throw new TypeError("Expected note text.");
            checkCommentAuthor(author);
            queue({op: "addExcelNote", ...target, text, author});
          },
          /** @param {{resolved?:boolean}=} options */
          getCommentThreads({resolved} = {}) {
            if (resolved !== undefined && typeof resolved !== "boolean") throw new TypeError("Expected a boolean resolved filter.");
            return call({op: "excelCommentThreads", ...target, resolved}).map(thread => Object.freeze({...thread,
              replies: Object.freeze(thread.replies.map(reply => Object.freeze(reply))),
            }));
          },
          getNotes: () => call({op: "excelNotes", ...target}).map(note => Object.freeze({...note,
            delete: () => queue({op: "deleteExcelNote", sheet: index, address: note.address}),
            setText(text) {
              if (typeof text !== "string") throw new TypeError("Expected cell note text.");
              queue({op: "setExcelNoteText", sheet: index, address: note.address, text});
            },
          })),
          autoFitColumns({maxWidth = 255} = {}) {
            if (!Number.isFinite(maxWidth) || maxWidth <= 0 || maxWidth > 255) throw new RangeError("Invalid maximum column width.");
            queue({op: "autoFitColumns", ...target, maxWidth});
          },
          getFormulaErrors: () => call({op: "excelFormulaErrors", ...target}),
          clearDataValidation: () => queue({op: "sheetClearValidation", ...target}),
          setDataValidation(rule) {
            const {type, allowBlank = true} = rule;
            if (type !== "list") {
              const {minimum, maximum} = rule;
              if (!["whole", "decimal", "textLength"].includes(type) || typeof allowBlank !== "boolean" ||
                  !Number.isFinite(minimum) || !Number.isFinite(maximum) || minimum > maximum ||
                  (type !== "decimal" && (!Number.isSafeInteger(minimum) || !Number.isSafeInteger(maximum))) ||
                  (type === "textLength" && minimum < 0)) throw new RangeError("Invalid inclusive validation bounds.");
              queue({op:"sheetSetNumericValidation", ...target, type, minimum, maximum, allowBlank});
              return;
            }
            const {choices} = rule;
            if (!Array.isArray(choices) || !choices.length || typeof allowBlank !== "boolean" ||
                choices.some(v => typeof v !== "string" || !v.length || /[,\u0000-\u001f]/.test(v)) ||
                choices.join(",").replace(/"/g, '""').length > 255)
              throw new TypeError("Expected comma-free list choices within 255 characters.");
            queue({op:"sheetSetListValidation", ...target, choices:[...choices], allowBlank});
          },
          getDataValidation: () => call({op: "excelDataValidation", ...target}),
          findAll: (needle, options = {}) => call({op: "excelFind", ...target, needle,
            wholeCell: options.wholeCell, limit: options.limit}),
          replaceAll: (needle, replacement, options = {}) => replacementResult({op: "excelReplace",
            ...target, needle, replacement, wholeCell: options.wholeCell}),
          fillFormula: formula => queue({op: "excelFillFormula", ...target, formula}),
          copyFrom(source, {mode}) {
            const from = excelRanges.get(source);
            if (!from) throw new TypeError("Expected a source range from this workbook.");
            queue({op: "excelCopy", ...target, sourceSheet: from.sheet, sourceAddress: from.address, mode});
          },
          summarize: (metrics = ["sum", "average", "count"]) => call({op: "sheetSummary", ...target, metrics}),
          setFormat(format) { queue({op: "sheetFormat", ...target, format: {...format}}); },
          readPage: options => readPage(options),
          read: ({fields = ["values"]} = {}) => call({op: "sheetRead", ...target, fields}),
          setValues: matrix => writeExcelMatrix("sheetValues", target, matrix),
          setFormulas: matrix => writeExcelMatrix("sheetFormulas", target, matrix),
        });
        excelRanges.set(range, target);
        return range;
      },
    });
  }
  function mentionedSheetObjects() {
    const sheet = workbook.getActiveWorksheet();
    return (metadata.mentions || []).map(ref => {
      if (ref.type === "table") return {type: "table", table: sheet.getTable(ref.key)};
      if (ref.type === "range") return {type: "range", range: sheet.getRange(ref.key)};
      return {type: "chart", chart: sheetChart(metadata.section, call({op: "sheetChartById", sheet: metadata.section, id: ref.key}), null)};
    });
  }
  /** @type {ExcelWorkbook} */
  const workbook = Object.freeze({
    getMentionedObject: () => mentionedSheetObjects()[0] ?? null,
    getMentionedObjects: mentionedSheetObjects,
    getIconSources: () => call({op: "chartIconSources"}),
    commands, sync,
    recalculate: () => queue({op: "recalculate"}),
    addWorksheet(name) {
      if (typeof name !== "string") throw new TypeError("Expected a worksheet name.");
      const sheet = {index: nextSheetIndex, name};
      queue({op: "sheetAdd", sheet: sheet.index, name}, () => { metadata.sheets.push(sheet); sheetOrder.push(sheet.index); });
      ++nextSheetIndex;
      return worksheet(sheet);
    },
    getCustomViews: () => call({op: "customWorkbookViews"}).map(view => Object.freeze({...view,
      apply: () => queue({op: "applyCustomWorkbookView", id: view.id}),
    })),
    getWorksheets: () => tabs(metadata.sheets.filter(s => !s.hidden), sheetOrder).map(worksheet),
    getHiddenWorksheets: () => tabs(metadata.sheets.filter(s => s.hidden), sheetOrder).map(worksheet),
    getSelectedRanges: () => metadata.selectionAreas.map(address => workbook.getActiveWorksheet().getRange(address)),
    getWorksheet(name) {
      const sheet = metadata.sheets.find(s => s.name === name);
      if (!sheet) throw new RangeError("Unknown worksheet: " + name);
      return worksheet(sheet);
    },
    getActiveWorksheet: () => worksheet(metadata.sheets.find(s => s.index === metadata.section)),
    getSelectedChart() {
      if (!metadata.selectedChartId) return null;
      const sheet = metadata.sheets.find(s => s.index === metadata.section);
      if (!sheet || sheet.hidden) return null;
      const chart = call({op: "sheetSelectedChart", sheet: sheet.index});
      return chart ? sheetChart(sheet.index, chart, null) : null;
    },
    getSelectedRange() {
      return metadata.selectionAddress ? this.getActiveWorksheet().getRange(metadata.selectionAddress) : null;
    },
  });
  let nextTextBoxHandle = -2;
  let nextChartHandle = -1000;
  let nextSlideIndex = slideOrder.length;
  function validSlideBounds(bounds) {
    return !!bounds && [bounds.x, bounds.y, bounds.width, bounds.height].every(Number.isFinite) &&
        Math.abs(bounds.x) <= 100000 && Math.abs(bounds.y) <= 100000 &&
        bounds.width >= 1 && bounds.width <= 100000 && bounds.height >= 1 && bounds.height <= 100000;
  }
  const slideSections = new WeakMap();
  const shapeSections = new WeakMap();
  const animationSections = new WeakMap();
  let nextAnimation = 1;
  function animationOptions(options, adding) {
    if (!options || typeof options !== "object" || Array.isArray(options) || !Object.keys(options).length ||
        (adding && !options.effect) || Object.keys(options).some(k => !["effect","start","by","direction","durationMs","delayMs","degrees","scale","repeatCount","autoReverse","animateBackground"].includes(k)) ||
        ("effect" in options && !["appear","disappear","fadeIn","fadeOut","wipeIn","wipeOut","rotation","scale"].includes(options.effect)) ||
        ("start" in options && !["onClick","withPrevious","afterPrevious"].includes(options.start)) ||
        ("by" in options && !["object","paragraph","series","category"].includes(options.by)) ||
        ("direction" in options && !["left","right","up","down"].includes(options.direction)) ||
        ["autoReverse","animateBackground"].some(k => k in options && typeof options[k] !== "boolean") ||
        ["degrees","scale","repeatCount"].some(k => k in options && (!Number.isFinite(options[k]) || (k !== "degrees" && options[k] <= 0))) ||
        ["durationMs","delayMs"].some(k => k in options && (!Number.isInteger(options[k]) || options[k] < 0 || options[k] > 0x7fffffff)))
      throw new TypeError("Specify a supported animation effect, start, direction, grouping or timing.");
    return {...options};
  }
  const syncedRotations = new Map();
  const syncedChartTitles = new Map();
  /** @returns {PresentationSlide} */
  function slide(entry) {
    const section = entry.index;
    const mentionedObjects = () => call({op: "mentionedSlideObjects", section}).map(target =>
        ({shape: shape(target.shape), chart: target.chart ? chart(target.chart) : null}));
    const setText = (id, text) => {
      if (typeof text !== "string") throw new TypeError("Expected slide text.");
      queue({op: "setShapeText", section, shape: id, text});
    };
    const rotate = (op, id, degrees) => {
      if (!Number.isFinite(degrees)) throw new TypeError("Specify a finite rotation in degrees.");
      queue({op, section, shape: id, degrees}, angle => syncedRotations.set(id, angle));
    };
    function animationMethods(id, forChart = false) {
      return {
        getAnimationCapabilities: () => Object.freeze(call({op: "animationCapabilities", section, shape: id})),
        addAnimation(options) {
          const settings = animationOptions(forChart ? {effect: "appear", ...options} : options, true);
          const info = {id: "new:" + nextAnimation++, shapeId: id, triggerShapeId: null, sequence: "main",
            canEdit: true, start: "onClick", by: "object", direction: "left", degrees: 90, scale: 1.2,
            repeatCount: 1, autoReverse: false, animateBackground: false,
            durationMs: ["appear","disappear"].includes(settings.effect) ? 1 : 500, delayMs: 0, ...settings};
          queue({op: "editSlideAnimation", action: "add", section, shape: id, id: info.id, options: settings},
              result => Object.assign(info, result));
          return animation(info);
        },
      };
    }
    const chart = item => bindShape(Object.freeze({...item,
      ...animationMethods(item.id, true),
      get title() { return syncedChartTitles.get(item.id) ?? item.title; },
      getSeries: () => chartSeriesHandles(call({op: "slideChartData", section, shape: item.id}),
        patch => queue({op: "slideChartFill", section, shape: item.id, ...patch}),
        (seriesIndex, sourceIndex) => {
          const target = {op: "slidePoint", section, shape: item.id, seriesIndex, sourceIndex};
          return pointMethods(action => call({...target, action}), (action, patch) => queue({...target, action, ...patch}));
        }),
      getLegendEntries: () => legendHandles(call({op: "slideLegendEntries", section, shape: item.id}),
        patch => queue({op: "slideLegendText", section, shape: item.id, ...patch})),
      getFormat: () => call({op: "slideChartFormat", section, shape: item.id}),
      getFirstSliceAngle: () => readPieAngle(call({op: "slideChartFormat", section, shape: item.id})),
      setFirstSliceAngle: degrees => queue({op: "slideChartUpdate", section, shape: item.id, firstSliceAngle: firstSliceAngle(degrees)}),
      update(options) {
        if (!options || Object.keys(options).some(key => !["dataLabels", "legend"].includes(key)))
          throw new TypeError("Supply legend or dataLabels for the slide chart.");
        queue({op: "slideChartUpdate", section, shape: item.id, ...chartPatch(options, false)});
      },
      setTitle(title) {
        if (typeof title !== "string" || !title.length) throw new TypeError("Supply a nonempty chart title.");
        queue({op: "slideChartSetTitle", section, shape: item.id, title}, () => syncedChartTitles.set(item.id, title));
      },
      getTitleAlignment: () => call({op: "getSlideTitleAlignment", section, shape: item.id}),
      setTitleAlignment(alignment) {
        if (!["left", "center", "right"].includes(alignment)) throw new TypeError("Choose left, center or right for the chart title.");
        queue({op: "setSlideTitleAlignment", section, shape: item.id, alignment});
      },
      ...categoryIconMethods(() => call({op: "getSlideCategoryIcons", section, shape: item.id}),
          () => call({op: "slideChartData", section, shape: item.id})[0]?.categories,
          patch => queue({op: "setSlideCategoryIcon", section, shape: item.id, ...patch})),
      readData: () => call({op: "slideChartData", section, shape: item.id}),
      setValues(points) {
        if (!Array.isArray(points) || !points.length || points.length > 65536 ||
            points.some(p => !p || !Number.isSafeInteger(p.seriesIndex) || !Number.isSafeInteger(p.pointIndex) ||
                p.seriesIndex < 0 || p.pointIndex < 0 || !Number.isFinite(p.value)))
          throw new TypeError("Specify existing series and point indices with finite numeric values.");
        queue({op: "slideChartValues", section, shape: item.id, points: points.map(({seriesIndex, pointIndex, value}) =>
            ({seriesIndex, pointIndex, value}))});
      },
    }));
    function findShapeText(id, text) {
      if (typeof text !== "string" || !text.length) throw new TypeError("Supply nonempty search text.");
      return call({op: "findShapeText", section, shape: id, text}).map(hit => Object.freeze({
        text, setTextFormat(font) {
          queue({op: "formatShapeRange", section, shape: id, ...hit, font: {...font}});
        },
      }));
    }
    function animation(item) {
      const submit = edit => {
        if (!item.canEdit) throw new Error("This animation is read-only.");
        queue({op: "editSlideAnimation", section, id: item.id, ...edit}, result => {
          if (result && typeof result === "object") Object.assign(item, result);
        });
      };
      const move = (action, other) => {
        if (animationSections.get(other) !== section || !other.canEdit)
          throw new TypeError("Choose an editable animation on the same slide.");
        submit({action, other: other.id});
      };
      const handle = {...item,
        clearTrigger: () => submit({action: "clearTrigger"}),
        copyTo(target) {
          if (!item.canEdit || shapeSections.get(target) !== section)
            throw new TypeError("Choose an editable animation and a target on the same slide.");
          const copy = {...item, id: "new:" + nextAnimation++, shapeId: target.id};
          queue({op: "editSlideAnimation", action: "copy", section, id: copy.id, source: item.id, shape: target.id},
              result => Object.assign(copy, result));
          return animation(copy);
        },
        update: options => submit({action: "update", options: animationOptions(options, false)}),
        remove: () => submit({action: "remove"}),
        moveBefore: other => move("moveBefore", other),
        moveAfter: other => move("moveAfter", other),
        setTrigger({on, shape: source}) {
          if (on !== "click" || shapeSections.get(source) !== section)
            throw new TypeError("Choose a click trigger shape on the same slide.");
          submit({action: "trigger", trigger: source.id});
        },
      };
      for (const key of Object.keys(item))
        Object.defineProperty(handle, key, {enumerable: true, get: () => item[key]});
      animationSections.set(handle, section);
      return Object.freeze(handle);
    }
    function bindShape(handle) {
      shapeSections.set(handle, section);
      return handle;
    }
    const shape = item => bindShape(Object.freeze({...item,
      ...animationMethods(item.id),
      getHyperlinks: () => call({op: "shapeHyperlinks", section, shape: item.id}).map(link => {
        if (link.section === undefined) return Object.freeze(link);
        const target = metadata.slides.find(s => s.index === link.section);
        if (!target) throw new Error("The target slide is unavailable.");
        return Object.freeze({trigger: link.trigger, slide: slide(target)});
      }),
      setHyperlink({slide: target}) {
        const destination = slideSections.get(target);
        if (destination === undefined) throw new TypeError("Choose a slide from this presentation.");
        queue({op: "setShapeHyperlink", section, shape: item.id, destination});
      },
      clearHyperlink: () => queue({op: "clearShapeHyperlink", section, shape: item.id}),
      findText: text => findShapeText(item.id, text),
      setZOrder(direction) {
        if (!["front", "back", "forward", "backward"].includes(direction)) throw new TypeError("Invalid stacking direction.");
        queue({op: "shapeZOrder", section, shape: item.id, direction});
      },
      setTextFormat(font) {
        if (!font || !Object.keys(font).length || Object.keys(font).some(key =>
            !["bold", "italic", "name", "size", "color"].includes(key))) throw new TypeError("Invalid slide text format.");
        queue({op: "formatShapeText", section, shape: item.id, font: {...font}});
      },
      setParagraphFormat(options) {
        if (!options || Object.keys(options).length !== 1 || !["left", "center", "right"].includes(options.alignment))
          throw new TypeError("Choose left, center or right for paragraph alignment.");
        queue({op: "formatShapeText", section, shape: item.id, alignment: options.alignment});
      },
      getChildren: () => call({op: "shapeChildren", section, shape: item.id}).map(shape),
      getCalloutTail: () => call({op: "getCalloutTail", section, shape: item.id}),
      setCalloutTail({lengthScale}) {
        if (!Number.isFinite(lengthScale) || lengthScale < 0 || lengthScale > 100)
          throw new RangeError("Specify a tail length scale from 0 to 100.");
        queue({op: "setCalloutTail", section, shape: item.id, lengthScale});
      },
      getShadow: () => call({op: "getShapeShadow", section, shape: item.id}),
      setShadow(shadow) {
        if (!shadow || !Object.keys(shadow).length || Object.keys(shadow).some(key =>
            key === "color" ? typeof shadow.color !== "string" || !/^#[0-9a-f]{6}$/i.test(shadow.color) :
            !["opacity", "blur", "offsetX", "offsetY"].includes(key) || !Number.isFinite(shadow[key])))
          throw new TypeError("Supply valid outer shadow properties.");
        queue({op: "setShapeShadow", section, shape: item.id, shadow: {...shadow}});
      },
      clearShadow: () => queue({op: "clearShapeShadow", section, shape: item.id}),
      get rotation() { return syncedRotations.get(item.id) ?? item.rotation; },
      setRotation: degrees => rotate("setShapeRotation", item.id, degrees),
      rotateBy: degrees => rotate("rotateShapeBy", item.id, degrees),
      getSize: () => call({op: "getShapeSize", section, shape: item.id}),
      setSize(size) {
        const keys = size && Object.keys(size);
        if (!keys?.length || keys.some(k => !["width", "height"].includes(k) || !Number.isFinite(size[k]) || size[k] < 1 || size[k] > 100000))
          throw new RangeError("Specify dimensions between 1 and 100000 DIP.");
        queue({op: "shapeSize", section, shape: item.id, ...size});
      },
      setPosition(position) {
        const keys = position && Object.keys(position);
        if (!keys?.length || keys.some(k => !["x", "y"].includes(k) || !Number.isFinite(position[k])))
          throw new TypeError("Specify a finite x or y coordinate.");
        queue({op: "shapePosition", section, shape: item.id, ...position});
      },
      setText: text => setText(item.id, text),
      getFill: () => call({op: "getShapeFill", section, shape: item.id}),
      getOutline: () => call({op: "getShapeOutline", section, shape: item.id}),
      setOutline({color, width, dash}) {
        if (dash !== undefined && !["solid", "dash", "dot"].includes(dash))
          throw new TypeError("Expected solid, dash or dot.");
        if (color === undefined && width === undefined && dash === undefined)
          throw new TypeError("Specify an outline color, width or dash style.");
        if (color !== undefined && color !== null && (typeof color !== "string" || !/^#[0-9a-f]{6}$/i.test(color)))
          throw new TypeError("Specify an outline color as #RRGGBB.");
        if (width !== undefined && (!Number.isFinite(width) || width < 0.1 || width > 512))
          throw new RangeError("Specify an outline width from 0.1 to 512 DIP.");
        queue({op: "shapeOutline", section, shape: item.id, color, width, dash});
      },
      setFill(fill) {
        if (typeof fill === "string") {
          queue({op: "shapeFill", section, shape: item.id, color: fill});
          return;
        }
        if (fill && typeof fill === "object" && "alpha" in fill) {
          if (!Number.isFinite(fill.alpha) || fill.alpha < 0 || fill.alpha > 1)
            throw new RangeError("Fill alpha must be between zero and one.");
          if (Object.keys(fill).length === 1) {
            queue({op: "shapeFill", section, shape: item.id, alpha: fill.alpha});
            return;
          }
        }
        if (fill && typeof fill === "object" && "color" in fill) {
          if ("bands" in fill || "gradient" in fill) throw new TypeError("Supply a single fill type.");
          queue({op: "shapeFill", section, shape: item.id, color: fill.color, alpha: fill.alpha});
          return;
        }
        if (!fill || typeof fill !== "object" || ("gradient" in fill) === ("bands" in fill))
          throw new TypeError("Specify a gradient or color bands.");
        const smooth = "gradient" in fill;
        const colors = smooth ? fill.gradient : fill.bands;
        const angle = fill.angle ?? 0;
        if (!Array.isArray(colors) || colors.length < 2 || colors.length > 16 ||
            !Number.isInteger(angle) || angle < 0 || angle >= 360 ||
            [...colors].some(color => typeof color !== "string" || !/^#[0-9a-f]{6}$/i.test(color)))
          throw new TypeError("Use 2 to 16 #RRGGBB colors and an integer angle from 0 to 359.");
        queue({op: "shapeFill", section, shape: item.id, [smooth ? "gradient" : "bands"]: [...colors], angle, alpha: fill.alpha});
      },
      moveBy({x, y}) {
        if (!Number.isSafeInteger(x) || !Number.isSafeInteger(y))
          throw new RangeError("Specify integer x and y offsets in DIP.");
        queue({op: "shapeMove", section, shape: item.id, x, y});
      },
      alignToSlide: axes => queue({op: "shapeAlign", section, shape: item.id, axes: {...axes}}),
    }));
    function addShape(preset, text, bounds) {
      if (typeof text !== "string" || !validSlideBounds(bounds))
        throw new TypeError("Specify text and slide bounds in DIP.");
      const id = nextTextBoxHandle--;
      queue({op: "addSlideTextBox", section, shape: id, text, bounds: {...bounds}, preset});
      return shape({id, name: preset || "Text Box", type: preset ? "shape" : "textBox", geometry: preset || "rect",
        text, bounds: {...bounds}, parentGroupId: null, rotation: 0, isTitle: false, isSmartArt: false,
        canSetHyperlink: true, canFill: true, canSetOutline: true, canSetZOrder: true, canAlign: true, canMove: true, canResize: true,
        canRotate: true, canFormatText: true, canSetText: true, canSetShadow: true, canAdjustCalloutTail: false});
    }
    const handle = Object.freeze({
      get number() { return slideOrder.indexOf(section) + 1; },
      get name() { return entry.name; },
      get hidden() { return entry.hidden; },
      insertAfter: (options = {}) => addPresentationSlide(options, section),
      moveTo: position => tabEdit("move", entry, true, position),
      setHidden: hidden => tabEdit("hidden", entry, true, hidden),
      rename: name => tabEdit("rename", entry, true, name),
      getSize: () => ({width: metadata.slideWidth, height: metadata.slideHeight}),
      alignShapes(ids, {horizontal, vertical}) {
        queue({op: "alignShapes", section, ids: [...ids], horizontal, vertical});
      },
      distributeShapes(ids, {axis}) {
        queue({op: "distributeShapes", section, ids: [...ids], axis});
      },
      getShapes: () => call({op: "shapes", section}).map(shape),
      addTextBox: ({text, bounds}) => addShape("", text, bounds),
      addConnector(fromShape, toShape, {arrow = false} = {}) {
        if (!fromShape || !toShape || !Number.isSafeInteger(fromShape.id) || !Number.isSafeInteger(toShape.id) ||
            fromShape.id === toShape.id || typeof arrow !== "boolean") throw new TypeError("Specify two different shapes and an optional arrow.");
        queue({op: "addSlideConnector", section, from: fromShape.id, to: toShape.id, arrow});
      },
      addShape(type, bounds) {
        if (!["rect", "roundRect", "ellipse"].includes(type)) throw new TypeError("Choose rect, roundRect or ellipse.");
        return addShape(type, "", bounds);
      },
      getCharts: () => call({op: "slideCharts", section}).map(chart),
      addChart({type, title = "", categories, series, bounds}) {
        if (!["columnClustered", "pie"].includes(type) || typeof title !== "string") throw new TypeError("Expected a column or pie chart.");
        const data = chartSeriesData({categories, series});
        if (type === "pie" && data.series.length !== 1) throw new TypeError("A pie chart accepts one series.");
        if (!data.categories.length || !data.series.length || data.series.some(s => s.values.length !== data.categories.length))
          throw new TypeError("Supply one value per category in every series.");
        const placement = bounds === undefined ? {x: metadata.slideWidth * .1, y: metadata.slideHeight * .1,
          width: metadata.slideWidth * .8, height: metadata.slideHeight * .8} : bounds;
        if (!validSlideBounds(placement)) throw new RangeError("Invalid chart bounds in DIP.");
        const id = nextChartHandle--;
        queue({op: "addSlideChart", section, shape: id, type, title, ...data, bounds: {...placement}});
        return chart({id, title, name: title || "Chart", canFormat: true, canSetTitle: !!title, canSetCategoryIcons: type === "pie", canSetTitleAlignment: !!title});
      },
      getAnimations: () => call({op: "slideAnimations", section}).map(animation),
      getTransition: () => Object.freeze(call({op: "slideTransition", section})),
      setTransition(patch) {
        if (!patch || typeof patch !== "object" || Array.isArray(patch) || !Object.keys(patch).length ||
            Object.keys(patch).some(key => !["type", "durationMs", "advanceOnClick", "advanceAfterMs"].includes(key)) ||
            ("type" in patch && typeof patch.type !== "string") ||
            ("durationMs" in patch && (!Number.isInteger(patch.durationMs) || patch.durationMs < 0 || patch.durationMs > 0x7fffffff)) ||
            ("advanceOnClick" in patch && typeof patch.advanceOnClick !== "boolean") ||
            ("advanceAfterMs" in patch && patch.advanceAfterMs !== null &&
             (!Number.isInteger(patch.advanceAfterMs) || patch.advanceAfterMs < 0 || patch.advanceAfterMs > 0xffffffff)))
          throw new TypeError("Supply a transition type, durationMs, advanceOnClick or advanceAfterMs.");
        queue({op: "setSlideTransition", section, patch: {...patch}});
      },
      getComments: () => call({op: "slideComments", section}).map(note => Object.freeze({...note,
        anchor: Object.freeze(note.anchor), shape: note.shape && shape(note.shape),
        replies: Object.freeze(note.replies.map(reply => Object.freeze(reply))),
      })),
      getSpeakerNotes: () => call({op: "speakerNotes", section}),
      setSpeakerNotes(text) {
        if (typeof text !== "string") throw new TypeError("Expected speaker notes text.");
        queue({op: "setSpeakerNotes", section, text: text.replace(/\r\n?/g, "\n")});
      },
      getTitleShape() {
        const item = call({op: "titleShape", section});
        return item === null ? null : shape(item);
      },
      getMentionedObject: () => mentionedObjects()[0] ?? null,
      getMentionedObjects: mentionedObjects,
      getSelectedShape() {
        const item = call({op: "selectedShape", section});
        return item === null ? null : shape(item);
      },
      getTextShapes: () => call({op: "slideShapes", section}).map(id => Object.freeze({
        id, findText: text => findShapeText(id, text),
        get text() { return call({op: "slideText", section, shape: id}); },
        setText: text => setText(id, text),
        replaceAll: (needle, replacement, options) => replace({section, shape: id}, needle, replacement, options),
      })),
      replaceAll: (needle, replacement, options) => replace({section}, needle, replacement, options),
    });
    slideSections.set(handle, section);
    return handle;
  }
  function addPresentationSlide({name = ""} = {}, after = undefined) {
    if (typeof name !== "string") throw new TypeError("Expected a slide name.");
    const entry = {index: nextSlideIndex++, name, hidden: false};
    function insertionIndex() {
      if (after === undefined) return slideOrder.length;
      const index = slideOrder.indexOf(insertedAfter.get(after) ?? after);
      if (index < 0) throw new RangeError("Unknown insertion anchor.");
      return index + 1;
    }
    queue({op: "addPresentationSlide", section: entry.index, name, after,
      get destination() { return after === undefined ? undefined : insertionIndex(); }}, () => {
      metadata.slides.push(entry);
      slideOrder.splice(insertionIndex(), 0, entry.index);
      if (after !== undefined) insertedAfter.set(after, entry.index);
    });
    return slide(entry);
  }
  /** @type {SlidePresentation} */
  const presentation = Object.freeze({
    commands, sync,
    getIconSources: () => call({op: "chartIconSources"}),
    addSlide: (options = {}) => addPresentationSlide(options),
    getSlides: () => tabs(metadata.slides, slideOrder).map(slide),
    getSelectedSlide: () => slide(metadata.slides[metadata.section]),
  });
  const entry = Object.freeze({
    async run(callback) {
      if (invoked) throw new Error("Use one run callback per script.");
      invoked = true;
      active = true;
      try {
        await callback(metadata.format === "xlsx" ? workbook : metadata.format === "pptx" ? presentation : doc);
        if (pending.length) throw new Error("Call doc.sync() to submit pending edits.");
        completed = true;
      } finally {
        active = false;
      }
    },
  });
  return async function invoke(script) {
    const report = ({text}) => { call({op: "report", text}); };
    const readReference = options => call({op: "readReference", options});
    const reference = metadata.reference && Object.freeze({
      info: metadata.reference,
      getTable(name) {
        if (metadata.reference.format !== "xlsx" || typeof name !== "string" || !name)
          throw new TypeError("Specify a formal table in the referenced workbook.");
        const handle = Object.freeze({name});
        tableSources.set(handle, {project(names) {
          if (!names.length || names.length > 1024) throw new RangeError("Select up to 1024 reference columns.");
          const limit = Math.floor(1024 / names.length);
          return cursor => readReference({action: "readTable", table: name, columns: names, limit, cursor});
        }});
        return handle;
      },
      read: (options = {}) => readReference(options),
      getOutline: (options = {}) => readReference({...options, action: "getOutline"}),
      findText: (text, options = {}) => readReference({...options, text, action: "findText"}),
      getCharts: (options = {}) => readReference({...options, action: "getCharts"}),
      readSection: options => readReference({...options, action: "readSection"}),
      getTables: (options = {}) => readReference({...options, action: "getTables"}),
      readTableMatrix: options => readReference({...options, action: "readTableMatrix"}),
      readChart: options => readReference({...options, action: "readChart"}),
      readRange: options => readReference({...options, action: "readRange"}),
      readTable: options => readReference({...options, action: "readTable"}),
      queryRows: options => readReference({...options, action: "queryRows"}),
      crossTab: options => readReference({...options, action: "crossTab"}).matrix,
      groupBy: options => readReference({...options, action: "groupBy"}),
    });
    await script(Object.freeze(metadata.format === "xlsx" ? {excel: entry, commands, report, reference} :
        metadata.format === "pptx" ? {slides: entry, commands, report, reference} : {word: entry, commands, report, reference}));
    if (!completed || active || pending.length) throw new Error("Await the run callback before returning.");
  };
})
