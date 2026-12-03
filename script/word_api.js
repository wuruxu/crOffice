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
      findAll(needle) {
        return call({op: "findAll", scope, needle}).map(range);
      },
      replaceAll(needle, replacement, options) {
        return replace(scope, needle, replacement, options);
      },
    };
  }

  function draftParagraphs(paragraphs) {
    return paragraphs.map(p => typeof p === "string" ? {role: "body", text: p} : {role: p.role, text: p.text});
  }

  /** @param {WordTableOptions=} options */
  function queueTable(op, target, rows, columns, options = {}) {
    if (!options || typeof options !== "object" || Array.isArray(options) ||
        Object.keys(options).some(key => key !== "headerFill"))
      throw new TypeError("Expected table options with an optional headerFill.");
    if (!Number.isSafeInteger(rows) || !Number.isSafeInteger(columns) || rows < 1 || columns < 1 || columns > 63)
      throw new RangeError("Invalid table dimensions.");
    let first;
    queue({op, ...target, rows, columns, headerFill: options.headerFill}, id => { first = id; });
    return tableHandle(rows, columns, (row, col) => ({
      key: row * columns + col,
      ids() {
        if (first === undefined) throw new Error("Sync before reading newly inserted paragraphs.");
        return [first + row * columns + col];
      },
    }));
  }

  /** @returns {WordRange} */
  function range(target) {
    const read = () => call({op: "read", ...target});
    function setFormat(format) {
      queue({op: "format", ...target, format: {...format}});
    }
    const font = /** @type {WordFont} */ ({});
    for (const key of ["bold", "italic", "name", "size", "color", "highlight", "strike", "underline"]) {
      Object.defineProperty(font, key, {
        get: () => read().font[key],
        set: value => setFormat({[key]: value}),
      });
    }
    return Object.freeze({
      ...search(target),
      get text() { return read().text; },
      set text(value) { queue({op: "replace", ...target, text: value}); },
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
      columns = Math.max(columns, entry.column + entry.span);
    }
    const rows = [...byRow.keys()].sort((a, b) => a - b);
    return tableHandle(rows.length, columns, (row, column) => {
      const cells = byRow.get(rows[row]);
      let cell = cells.get(column);
      if (!cell) {
        for (const candidate of cells.values()) {
          if (column > candidate.start && column < candidate.start + candidate.span) { cell = candidate; break; }
        }
      }
      if (cell?.anchor !== undefined) cell = bySource.get(cell.anchor);
      return cell ? {key: cell.ids[0], ids: () => cell.ids} : null;
    });
  }

  /** @returns {WordTable} */
  function tableHandle(rowCount, columnCount, resolve) {
    function check(index, size) {
      if (!Number.isSafeInteger(index) || index < 0 || index >= size) throw new RangeError("Cell outside this table.");
    }
    function format(cells, patch) {
      if (!patch || Object.keys(patch).some(k => k !== "font" && k !== "fill"))
        throw new TypeError("Expected a cell font or fill.");
      queue({op: "tableCells", get cells() { return cells.map(cell => cell.ids()); }, fill: patch.fill,
        font: patch.font === undefined ? undefined : {...patch.font}});
    }
    return Object.freeze({
      rowCount, columnCount,
      getCell(row, col) {
        check(row, rowCount); check(col, columnCount);
        const cell = resolve(row, col);
        return cell ? Object.freeze({getParagraphs: () => cell.ids().map(paragraph),
          setFormat: patch => format([cell], patch)}) : null;
      },
      getRow(row) {
        check(row, rowCount);
        return Object.freeze({setFormat(patch) {
          const cells = new Map();
          for (let col = 0; col < columnCount; ++col) {
            const cell = resolve(row, col);
            if (cell) cells.set(cell.key, cell);
          }
          format([...cells.values()], patch);
        }});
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
      findAll: (needle, {includeSubchapters = true} = {}) =>
          search(scope(includeSubchapters)).findAll(needle),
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

  /** @type {WordDocument} */
  const doc = Object.freeze({
    commands,
    body: Object.freeze({...search("body"), getParagraphs: () => (chaptersMoved ? call({op: "bodyIds"}) : metadata.body).map(paragraph),
      readParagraphs({fields = ["text", "editable", "alignment"], offset = 0, limit = metadata.body.length} = {}) {
        if (!Number.isSafeInteger(offset) || offset < 0 || offset > 2147483647 ||
            !Number.isSafeInteger(limit) || limit < 0 || limit > 2147483647)
          throw new RangeError("Invalid paragraph offset or limit.");
        return call({op: "readParagraphs", fields, offset, limit});
      },
      getTables: () => call({op: "tables"}).map(table),
    }),
    sections: Object.freeze(Array.from({length: metadata.sections}, (_, index) => Object.freeze({
      getPageSetup: () => call({op: "getPageSetup", section: index}),
      setPageSetup: setup => queue({op: "setPageSetup", section: index, setup: {...setup}}),
      getHeader: kind => story(index, true, kind),
      getFooter: kind => story(index, false, kind),
    }))),
    /** @param {{resolved?: boolean}=} options */
    getComments({resolved} = {}) {
      if (resolved !== undefined && typeof resolved !== "boolean") throw new TypeError("Expected a boolean resolved filter.");
      const point = endpoint => Object.freeze({...endpoint, paragraph: paragraph(endpoint.paragraphId)});
      return call({op: "comments", resolved}).map(thread => Object.freeze({...thread,
        anchor: thread.anchor && Object.freeze({start: point(thread.anchor.start), end: point(thread.anchor.end)}),
        setResolved(value) {
          if (typeof value !== "boolean") throw new TypeError("Expected a boolean resolution.");
          queue({op: "resolveComment", id: thread.id, resolved: value});
        },
      }));
    },
    getChapters: () => call({op: "chapters"}).map(chapter),
    getParagraphStyles: () => call({op: "paragraphStyles"}),
    updateTableOfContents: ({mode = "all"} = {}) => queue({op: "refreshToc", mode}),
    createDraft(paragraphs) { queue({op: "createDraft", paragraphs: draftParagraphs(paragraphs)}); },
    insertTable(rows, columns, options) { return queueTable("insertTableAtSelection", {}, rows, columns, options); },
    getCurrentTable() {
      if (!metadata.hasSelection) return null;
      const entries = call({op: "currentTable"});
      return entries ? table(entries) : null;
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

  function excelRows(sheet, layout, conditions = [], visibleRows = false) {
    function query(column, metrics, groupColumn) {
      return call({op: "excelQuery", sheet, address: layout.data ?? layout.address, empty: layout.data === null,
        conditions, visibleRows, valueColumn: excelColumn(layout, column).index, metrics, groupColumn});
    }
    return Object.freeze({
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
      where(condition) {
        const filter = {column: excelColumn(layout, condition.column).index, op: condition.op ?? "eq", value: condition.value};
        return excelRows(sheet, layout, [...conditions, filter], visibleRows);
      },
      summarize: (column, metrics = ["sum", "average", "count", "rowCount"]) => query(column, metrics, undefined),
      groupBy: (key, column, metrics = ["sum", "rowCount"]) => query(column, metrics, excelColumn(layout, key).index),
    });
  }

  // Physical snapshot IDs stay fixed. The order arrays describe the package after
  // earlier operations and translate handles to the indices expected by OOXML.
  const sheetOrder = Array.from({length: metadata.sheetCount || 0}, (_, i) => i);
  const slideOrder = (metadata.slides || []).map(s => s.index);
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
        const visible = slides ? order : tabs(metadata.sheets.filter(s => !s.hidden), order).map(s => s.index);
        const destination = order.indexOf(visible[value - 1]);
        order.splice(order.indexOf(entry.index), 1);
        order.splice(destination, 0, entry.index);
      }
    });
  }

  /** @returns {ExcelWorksheet} */
  function worksheet(entry) {
    const index = entry.index;
    return Object.freeze({
      get name() { return entry.name; },
      rename: name => tabEdit("rename", entry, false, name),
      moveTo: position => tabEdit("move", entry, false, position),
      setHidden: hidden => tabEdit("hidden", entry, false, hidden),
      setTabColor: color => tabEdit("color", entry, false, color),
      recalculate: () => queue({op: "recalculate", sheet: index}),
      getNamedRange(name) {
        if (typeof name !== "string" || !name.length) throw new TypeError("Expected a defined name.");
        const target = call({op: "namedRange", sheet: index, name});
        if (target === null) return null;
        return worksheet(metadata.sheets.find(s => s.index === target.sheet)).getRange(target.address);
      },
      getPivotTables: () => call({op: "pivots", sheet: index}).map(({id, name, address}) => Object.freeze({
        name, address, refresh: () => queue({op: "refreshPivot", sheet: index, id}),
      })),
      getTable(name) {
        if (typeof name !== "string") throw new TypeError("Expected a table name.");
        const target = this.getTables().find(table => table.name.toLowerCase() === name.toLowerCase());
        if (!target) throw new RangeError("Unknown table: " + name);
        return target;
      },
      getTables() {
        const layouts = () => call({op: "excelTables", sheet: index});
        return layouts().map(initial => {
          const table = initial.name;
          const target = {sheet: index, table};
          let layout = initial;
          let revision = tableRevision;
          const current = () => {
            if (revision !== tableRevision) {
              layout = layouts().find(item => item.name === table);
              if (!layout) throw new RangeError("The table is unavailable.");
              revision = tableRevision;
            }
            return layout;
          };
          const rows = () => excelRows(index, current());
          const rangeAt = address => address === null ? null : this.getRange(address);
          return Object.freeze({
            name: table,
            get address() { return current().address; },
            get columnNames() { return Object.freeze(current().columns.map(col => col.name)); },
            getColumn: name => rangeAt(excelColumn(current(), name).address),
            visibleRows: () => excelRows(index, current(), [], true),
            getFilters: () => call({op: "tableFilters", ...target}),
            getSort: () => call({op: "tableSortState", ...target}),
            getDataRange: () => rangeAt(current().data),
            where: condition => rows().where(condition),
            groupBy: (key, col, metrics) => rows().groupBy(key, col, metrics),
            summarize: (col, metrics) => rows().summarize(col, metrics),
            selectColumns: names => rows().selectColumns(names),
            updateRowsByKey(keyColumn, records) {
              if (typeof keyColumn !== "string" || !Array.isArray(records) || !records.length ||
                  records.some(r => !r || typeof r !== "object" || Array.isArray(r) ||
                    Object.values(r).some(v => v !== null && typeof v !== "boolean" && typeof v !== "string" &&
                      !Number.isFinite(v)))) throw new TypeError("Supply a key column and records of Excel cell values.");
              let counts;
              const read = () => {
                if (!counts) throw new Error("Call sync() before reading row counts.");
                return counts;
              };
              queue({op: "tableUpdateByKey", ...target, column: keyColumn, records: records.map(r => ({...r}))},
                  value => { counts = value; });
              return Object.freeze({get matched() { return read().matched; }, get modified() { return read().modified; }});
            },
            appendRows(records) {
              if (!Array.isArray(records) || records.some(r => !r || typeof r !== "object" || Array.isArray(r) ||
                  Object.values(r).some(v => v !== null && typeof v !== "string" && typeof v !== "boolean" &&
                      !Number.isFinite(v)))) throw new TypeError("Supply records of Excel cell values.");
              queue({op: "tableAppend", ...target, records: records.map(r => ({...r}))}, () => ++tableRevision);
            },
            setFilterValues(column, values) {
              if (!Array.isArray(values) || !values.length || values.some(v => typeof v !== "string"))
                throw new TypeError("Supply a nonempty array of display strings.");
              queue({op: "tableFilter", ...target, column, values: [...values]});
            },
            clearFilter: column => queue({op: "tableClearFilter", ...target, column}),
            sortBy: keys => queue({op: "tableSort", ...target, keys: keys.map(key => ({...key}))}),
            reapplySort: () => queue({op: "tableReapplySort", ...target}),
          });
        });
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
            summarize: (metrics = ["sum", "average", "count"]) =>
                call({op: "sheetSummary", ...target, metrics, visibleOnly: true}),
          }),
          clearContents({kind = "constants"} = {}) {
            if (kind !== "constants") throw new RangeError("Expected clearContents kind constants.");
            queue({op: "excelClearConstants", ...target});
          },
          groupBy: (key, column, metrics) => excelRows(index, headers(undefined)).groupBy(key, column, metrics),
          getFormat: () => call({op: "excelFormat", ...target}),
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
          read: ({fields = ["values"]} = {}) => call({op: "sheetRead", ...target, fields}),
          setValues: matrix => writeExcelMatrix("sheetValues", target, matrix),
          setFormulas: matrix => writeExcelMatrix("sheetFormulas", target, matrix),
        });
        excelRanges.set(range, target);
        return range;
      },
    });
  }
  /** @type {ExcelWorkbook} */
  const workbook = Object.freeze({
    commands, sync,
    recalculate: () => queue({op: "recalculate"}),
    addWorksheet(name) {
      if (typeof name !== "string") throw new TypeError("Expected a worksheet name.");
      const sheet = {index: nextSheetIndex, name};
      queue({op: "sheetAdd", sheet: sheet.index, name}, () => { metadata.sheets.push(sheet); sheetOrder.push(sheet.index); });
      ++nextSheetIndex;
      return worksheet(sheet);
    },
    getWorksheets: () => tabs(metadata.sheets.filter(s => !s.hidden), sheetOrder).map(worksheet),
    getHiddenWorksheets: () => tabs(metadata.sheets.filter(s => s.hidden), sheetOrder).map(worksheet),
    getSelectedRanges: () => metadata.selectionAreas.map(address => workbook.getActiveWorksheet().getRange(address)),
    getWorksheet(name) {
      const sheet = metadata.sheets.find(s => s.name === name);
      if (!sheet) throw new RangeError("Unknown worksheet: " + name);
      return worksheet(sheet);
    },
    getActiveWorksheet: () => worksheet(metadata.sheets.find(s => s.index === metadata.section)),
    getSelectedRange() {
      return metadata.selectionAddress ? this.getActiveWorksheet().getRange(metadata.selectionAddress) : null;
    },
  });
  /** @returns {PresentationSlide} */
  function slide(entry) {
    const section = entry.index;
    const shape = item => Object.freeze({...item,
      setFill: color => queue({op: "shapeFill", section, shape: item.id, color}),
      alignToSlide: axes => queue({op: "shapeAlign", section, shape: item.id, axes: {...axes}}),
    });
    return Object.freeze({
      get number() { return slideOrder.indexOf(section) + 1; },
      get name() { return entry.name; },
      get hidden() { return entry.hidden; },
      moveTo: position => tabEdit("move", entry, true, position),
      setHidden: hidden => tabEdit("hidden", entry, true, hidden),
      rename: name => tabEdit("rename", entry, true, name),
      getShapes: () => call({op: "shapes", section}).map(shape),
      getSelectedShape() {
        const item = call({op: "selectedShape", section});
        return item === null ? null : shape({id: item});
      },
      getTextShapes: () => call({op: "slideShapes", section}).map(id => Object.freeze({
        id,
        get text() { return call({op: "slideText", section, shape: id}); },
        replaceAll: (needle, replacement, options) => replace({section, shape: id}, needle, replacement, options),
      })),
      replaceAll: (needle, replacement, options) => replace({section}, needle, replacement, options),
    });
  }
  /** @type {SlidePresentation} */
  const presentation = Object.freeze({
    commands, sync,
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
    await script(Object.freeze(metadata.format === "xlsx" ? {excel: entry, commands} :
        metadata.format === "pptx" ? {slides: entry, commands} : {word: entry, commands}));
    if (!completed || active || pending.length) throw new Error("Await the run callback before returning.");
  };
})
