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
      insertTableAfter(rows, columns) { queue({op: "insertTable", ...target, rows, columns}); },
    });
  }

  /** @returns {WordParagraph} */
  function paragraph(id) {
    const describe = () => call({op: "paragraph", id});
    return Object.freeze({
      get text() { return describe().text; },
      get editable() { return describe().editable; },
      get alignment() { return describe().alignment; },
      set alignment(value) { queue({op: "align", id, alignment: value}); },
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
    return Object.freeze({
      rowCount: rows.length,
      columnCount: columns,
      getCell(row, column) {
        if (!Number.isInteger(row) || !Number.isInteger(column) ||
            row < 0 || row >= rows.length || column < 0 || column >= columns)
          throw new RangeError("Cell outside this table.");
        const cells = byRow.get(rows[row]);
        let cell = cells.get(column);
        if (!cell) {
          for (const candidate of cells.values()) {
            if (candidate.start < column && column < candidate.start + candidate.span) {
              cell = candidate;
              break;
            }
          }
        }
        if (cell?.anchor !== undefined) cell = bySource.get(cell.anchor);
        return cell ? Object.freeze({getParagraphs: () => cell.ids.map(paragraph)}) : null;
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

  /** @type {WordDocument} */
  const doc = Object.freeze({
    commands,
    body: Object.freeze({...search("body"), getParagraphs: () => metadata.body.map(paragraph),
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
    createDraft(paragraphs) { queue({op: "createDraft", paragraphs: draftParagraphs(paragraphs)}); },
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

  const excelRanges = new WeakMap();

  function excelColumn(layout, name) {
    if (typeof name !== "string" || !name.length) throw new TypeError("Expected a column header.");
    const fold = text => text.normalize("NFC").toLowerCase();
    const columns = layout.columns.filter(column => fold(column.name) === fold(name));
    if (columns.length !== 1) throw new RangeError(columns.length ? "Ambiguous header: " + name : "Unknown header: " + name);
    return columns[0];
  }

  function excelRows(sheet, layout, conditions = []) {
    function query(column, metrics, groupColumn) {
      return call({op: "excelQuery", sheet, address: layout.data ?? layout.address, empty: layout.data === null,
        conditions, valueColumn: excelColumn(layout, column).index, metrics, groupColumn});
    }
    return Object.freeze({
      where(condition) {
        const filter = {column: excelColumn(layout, condition.column).index, op: condition.op ?? "eq", value: condition.value};
        return excelRows(sheet, layout, [...conditions, filter]);
      },
      summarize: (column, metrics = ["sum", "average", "count", "rowCount"]) => query(column, metrics, undefined),
      groupBy: (key, column, metrics = ["sum", "rowCount"]) => query(column, metrics, excelColumn(layout, key).index),
    });
  }

  /** @returns {ExcelWorksheet} */
  function worksheet({index, name}) {
    return Object.freeze({name,
      getTables() {
        return call({op: "excelTables", sheet: index}).map(layout => {
          const rows = excelRows(index, layout);
          return Object.freeze({name: layout.name, address: layout.address,
            columnNames: Object.freeze(layout.columns.map(column => column.name)),
            getColumn: name => {
              const address = excelColumn(layout, name).address;
              return address === null ? null : this.getRange(address);
            },
            getDataRange: () => layout.data === null ? null : this.getRange(layout.data),
            where: rows.where, groupBy: rows.groupBy, summarize: rows.summarize,
          });
        });
      },
      getUsedRange() {
        const address = call({op: "sheetUsedRange", sheet: index});
        return address === null ? null : this.getRange(address);
      },
      getRange(address) {
        const target = {sheet: index, address};
        function write(op, matrix) {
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
        const headers = headerRow => {
          if (headerRow !== undefined && !Number.isInteger(headerRow)) throw new TypeError("Expected a worksheet row number.");
          return call({op: "excelHeaders", ...target, headerRow});
        };
        const range = Object.freeze({
          address,
          getColumnByHeader: (name, headerRow) => {
            const column = excelColumn(headers(headerRow), name);
            return column.address === null ? null : this.getRange(column.address);
          },
          where: condition => excelRows(index, headers(undefined)).where(condition),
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
          setValues: matrix => write("sheetValues", matrix),
          setFormulas: matrix => write("sheetFormulas", matrix),
        });
        excelRanges.set(range, target);
        return range;
      },
    });
  }
  /** @type {ExcelWorkbook} */
  const workbook = Object.freeze({
    commands, sync,
    getWorksheets: () => metadata.sheets.map(worksheet),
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
  /** @type {SlidePresentation} */
  const presentation = Object.freeze({
    commands, sync,
    getSelectedSlide: () => Object.freeze({
      number: metadata.page,
      getTextShapes: () => call({op: "slideShapes"}).map(id => Object.freeze({
        id,
        get text() { return call({op: "slideText", shape: id}); },
        replaceAll: (needle, replacement, options) => replace({shape: id}, needle, replacement, options),
      })),
      replaceAll: (needle, replacement, options) => replace("slide", needle, replacement, options),
    }),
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
