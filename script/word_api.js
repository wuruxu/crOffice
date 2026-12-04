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
      getHyperlinks: () => call({op: "wordHyperlinks", ...target}),
      setHyperlink: ({bookmark}) => queue({op: "wordSetHyperlink", ...target, bookmark}),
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

  /** @returns {WordTable} */
  function tableHandle(rowCount, columnCount, anchor, original) {
    // A handle keeps its row key while queued insertions change physical positions.
    const order = Array.from({length: rowCount}, (_, row) => row);
    const addedRows = new Map(), addedColumns = new Map();
    function resolve(row, col) {
      const key = order[row];
      const added = addedRows.get(key)?.[col];
      if (added) return added;
      const id = addedColumns.get(col)?.get(key);
      return id === undefined ? original(key, col) : {key: id, ids: () => [id]};
    }
    function append(column, values, relative = undefined, after = false) {
      const donor = () => relative === undefined ? rowCount - 1 : order.indexOf(relative);
      const position = () => relative === undefined ? rowCount : donor() + Number(after);
      queue({op: column ? "appendWordColumn" : relative === undefined ? "appendWordRow" : "insertWordRow",
        get id() { return anchor(); }, get rows() { return rowCount; }, get columns() { return columnCount; }, values,
        get position() { return column ? undefined : position(); }, get donor() { return column ? undefined : donor(); },
        get templates() {
          const at = position();
          if (!column && at < rowCount && values.some((text, c) => text && resolve(at, c)?.vertical))
            throw new RangeError("Cannot place text inside a continuing vertical merge.");
          return Array.from({length: column ? rowCount : columnCount}, (_, i) =>
            resolve(column ? i : donor(), column ? columnCount - 1 : i)?.ids()[0] ?? null);
        },
      }, ids => {
        if (column) {
          addedColumns.set(columnCount++, new Map(order.map((key, i) => [key, ids[i]])));
          return;
        }
        const at = position();
        const cells = ids.map((id, col) => {
          const next = at < rowCount ? resolve(at, col) : null;
          return next?.vertical ? next : {key: id, ids: () => [id]};
        });
        addedRows.set(rowCount, cells);
        order.splice(at, 0, rowCount++);
      });
    }
    function check(index, size) {
      if (!Number.isSafeInteger(index) || index < 0 || index >= size) throw new RangeError("Cell outside this table.");
    }
    function format(cells, patch) {
      if (!patch || Object.keys(patch).some(k => k !== "font" && k !== "fill"))
        throw new TypeError("Expected a cell font or fill.");
      queue({op: "tableCells", get cells() { return cells.map(cell => cell.ids()); }, fill: patch.fill,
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
      get rowCount() { return rowCount; },
      get columnCount() { return columnCount; },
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
        if (!matches.length) return null;
        const index = matches[0];
        const table = this;
        return Object.freeze({
          index,
          setValues(values, {startRow = 1} = {}) {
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
            for (let r = 0; r < rowCount; ++r) {
              const cell = resolve(r, index);
              if (cell) cells.set(cell.key, cell);
            }
            format([...cells.values()], patch);
          },
        });
      },
      setRepeatHeaderRows(count) {
        if (!Number.isSafeInteger(count) || count < 0) throw new RangeError("Invalid header row count.");
        queue({op: "repeatWordHeaders", get id() { return anchor(); }, count,
          get rows() { return rowCount; }, get columns() { return columnCount; }});
      },
      getCell(row, col) {
        check(row, rowCount); check(col, columnCount);
        const cell = resolve(row, col);
        return cell ? Object.freeze({getParagraphs: () => cell.ids().map(paragraph),
          setFormat: patch => format([cell], patch)}) : null;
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
        return Object.freeze({
          get index() { return order.indexOf(key); },
          insertBefore(values) { insertRelative(key, values, false); },
          insertAfter(values) { insertRelative(key, values, true); },
          getValues(names) {
            const fields = namedColumns(names);
            const position = order.indexOf(key);
            const cells = Array.from(fields.keys(), col => {
              const cell = resolve(position, col);
              return cell && !cell.covered ? cell.ids() : null;
            });
            const [values] = call({op: "readWordMatrix", matrix: [cells]});
            return Object.fromEntries(Array.from(fields.values(), (name, i) => [name, values[i]]));
          },
          setValues(record) {
            const cells = [], texts = [];
            const position = order.indexOf(key);
            for (const [col, value] of namedValues(record)) {
              const cell = resolve(position, col);
              if (!cell || cell.covered) throw new RangeError("Cannot write an omitted or covered cell.");
              cells.push(cell); texts.push(value);
            }
            queue({op: "tableCells", get cells() { return cells.map(cell => cell.ids()); }, texts});
          },
          setFormat(patch) {
            const position = order.indexOf(key);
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
    getBookmarks: () => call({op: "bookmarks"}).map(name => Object.freeze({name,
      getRanges: () => call({op: "bookmarkRanges", name}).map(range),
    })),
    getChapters: () => call({op: "chapters"}).map(chapter),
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
      if (!["columnClustered", "columnStacked"].includes(options.type)) throw new TypeError("Unknown column chart type.");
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
    if ("dataLabels" in options) {
      const labels = options.dataLabels;
      if (!labels || typeof labels.showValue !== "boolean" || Object.keys(labels).some(k => k !== "showValue"))
        throw new TypeError("Expected dataLabels.showValue.");
      patch.dataLabels = {showValue: labels.showValue};
    }
    if (!Object.keys(patch).length) throw new TypeError("Supply at least one chart property.");
    return patch;
  }

  function chartSource(range) {
    const source = excelRanges.get(range);
    if (!source) throw new TypeError("Use a source range from this workbook.");
    return {sourceSheet: source.sheet, sourceAddress: source.address};
  }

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
      readData: () => call({op: "sheetChartData", sheet, id: current().id}),
      getFormat: () => call({op: "sheetChartFormat", sheet, id: current().id}),
      getSeries: () => call({op: "sheetChartSeries", sheet, id: current().id}).map(({id, name}) => {
        const read = op => call({op, sheet, id: current().id, seriesId:id});
        const paint = (format, sourceIndex) => {
          if (!format || typeof format.fill !== "string" || !/^#[0-9a-f]{6}$/i.test(format.fill) ||
              Object.keys(format).some(k => k !== "fill")) throw new TypeError("Expected a fill in #RRGGBB format.");
          edit({seriesFormat: {id, fill: format.fill, sourceIndex}});
        };
        return Object.freeze({
          id, name, getFormat: () => read("sheetSeriesFormat"), setFormat: format => paint(format, undefined),
          getPoints: () => read("sheetSeriesPoints").map(point => Object.freeze({...point,
            setFormat: format => paint(format, point.sourceIndex)})),
        });
      }),
      setSource: range => edit(chartSource(range)),
      update: options => edit(chartPatch(options, false)),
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
      getCharts: () => call({op: "sheetCharts", sheet: index}).map(item => sheetChart(index, item, null)),
      addChart(options) {
        const patch = chartPatch(options, true);
        return sheetChart(index, null, {op: "sheetAddChart", sheet: index, ...patch, ...chartSource(options.source)});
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
          const rows = () => excelRows(index, current(), [], false, current);
          const rangeAt = address => address === null ? null : this.getRange(address);
          return Object.freeze({
            name: table,
            get address() { return current().address; },
            get columnNames() { return Object.freeze(current().columns.map(col => col.name)); },
            getColumn: name => rangeAt(excelColumn(current(), name).address),
            visibleRows: () => excelRows(index, current(), [], true, current),
            getFilters: () => call({op: "tableFilters", ...target}),
            getSort: () => call({op: "tableSortState", ...target}),
            getDataRange: () => rangeAt(current().data),
            where: condition => rows().where(condition),
            groupBy: (key, col, metrics) => rows().groupBy(key, col, metrics),
            crossTab: options => rows().crossTab(options),
            summarize: (col, metrics) => rows().summarize(col, metrics),
            selectColumns: names => rows().selectColumns(names),
            updateRowsByKey(keyColumn, records) {
              if (typeof keyColumn !== "string") throw new TypeError("Supply a key column.");
              return rowEditResult({op: "tableUpdateByKey", ...target, column: keyColumn, records: tableRecords(records)});
            },
            upsertRowsByKey(keyColumn, records) {
              if (typeof keyColumn !== "string") throw new TypeError("Supply a key column.");
              let counts;
              const read = () => {
                if (!counts) throw new Error("Call sync() before reading row counts.");
                return counts;
              };
              queue({op: "tableUpsertByKey", ...target, column: keyColumn, records: tableRecords(records)}, result => {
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
          clearContents({kind = "constants"} = {}) {
            if (kind !== "constants") throw new RangeError("Expected clearContents kind constants.");
            queue({op: "excelClearConstants", ...target});
          },
          crossTab: options => excelRows(index, headers(undefined)).crossTab(options),
          groupBy: (key, column, metrics) => excelRows(index, headers(undefined)).groupBy(key, column, metrics),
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
          getConditionalFormats: () => call({op: "excelConditionalFormats", ...target}),
          getHyperlinks: () => call({op: "excelHyperlinks", ...target}),
          getNotes: () => call({op: "excelNotes", ...target}),
          autoFitColumns({maxWidth = 255} = {}) {
            if (!Number.isFinite(maxWidth) || maxWidth <= 0 || maxWidth > 255) throw new RangeError("Invalid maximum column width.");
            queue({op: "autoFitColumns", ...target, maxWidth});
          },
          getFormulaErrors: () => call({op: "excelFormulaErrors", ...target}),
          setDataValidation({type, choices, allowBlank = true}) {
            if (type !== "list" || !Array.isArray(choices) || !choices.length || typeof allowBlank !== "boolean" ||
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
  /** @returns {PresentationSlide} */
  function slide(entry) {
    const section = entry.index;
    const setText = (id, text) => {
      if (typeof text !== "string") throw new TypeError("Expected slide text.");
      queue({op: "setShapeText", section, shape: id, text});
    };
    const shape = item => Object.freeze({...item,
      setSize(size) {
        const keys = size && Object.keys(size);
        if (!keys || keys.length !== 1 || !["width", "height"].includes(keys[0]) ||
            !Number.isFinite(size[keys[0]]) || size[keys[0]] < 1 || size[keys[0]] > 100000)
          throw new RangeError("Specify one picture dimension between 1 and 100000 DIP.");
        queue({op: "shapeSize", section, shape: item.id, ...size});
      },
      setText: text => setText(item.id, text),
      setOutline({color, width}) {
        if (color === undefined && width === undefined)
          throw new TypeError("Specify an outline color or width.");
        if (color !== undefined && (typeof color !== "string" || !/^#[0-9a-f]{6}$/i.test(color)))
          throw new TypeError("Specify an outline color as #RRGGBB.");
        if (width !== undefined && (!Number.isFinite(width) || width < 0.1 || width > 512))
          throw new RangeError("Specify an outline width from 0.1 to 512 DIP.");
        queue({op: "shapeOutline", section, shape: item.id, color, width});
      },
      setFill(fill) {
        if (typeof fill === "string") {
          queue({op: "shapeFill", section, shape: item.id, color: fill});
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
        queue({op: "shapeFill", section, shape: item.id, [smooth ? "gradient" : "bands"]: [...colors], angle});
      },
      moveBy({x, y}) {
        if (!Number.isSafeInteger(x) || !Number.isSafeInteger(y))
          throw new RangeError("Specify integer x and y offsets in DIP.");
        queue({op: "shapeMove", section, shape: item.id, x, y});
      },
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
      getCharts: () => call({op: "slideCharts", section}).map(item => Object.freeze({...item,
        readData: () => call({op: "slideChartData", section, shape: item.id}),
        setValues(points) {
          if (!Array.isArray(points) || !points.length || points.length > 65536 ||
              points.some(p => !p || !Number.isSafeInteger(p.seriesIndex) || !Number.isSafeInteger(p.pointIndex) ||
                  p.seriesIndex < 0 || p.pointIndex < 0 || !Number.isFinite(p.value)))
            throw new TypeError("Specify existing series and point indices with finite numeric values.");
          queue({op: "slideChartValues", section, shape: item.id, points: points.map(({seriesIndex, pointIndex, value}) =>
              ({seriesIndex, pointIndex, value}))});
        },
      })),
      getSpeakerNotes: () => call({op: "speakerNotes", section}),
      getTitleShape() {
        const item = call({op: "titleShape", section});
        return item === null ? null : shape(item);
      },
      getSelectedShape() {
        const item = call({op: "selectedShape", section});
        return item === null ? null : shape(item);
      },
      getTextShapes: () => call({op: "slideShapes", section}).map(id => Object.freeze({
        id,
        get text() { return call({op: "slideText", section, shape: id}); },
        setText: text => setText(id, text),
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
    const report = ({text}) => { call({op: "report", text}); };
    await script(Object.freeze(metadata.format === "xlsx" ? {excel: entry, commands, report} :
        metadata.format === "pptx" ? {slides: entry, commands, report} : {word: entry, commands, report}));
    if (!completed || active || pending.length) throw new Error("Await the run callback before returning.");
  };
})
