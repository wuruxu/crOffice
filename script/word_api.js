// Installed in a fresh context for each invocation. Document offsets are UTF-16.
(function createOffice(native, metadata, selection) {
  let active = false;
  let invoked = false;
  let completed = false;
  const pending = [];
  let edited = false;
  let history = false;

  function call(request) {
    if (!active) throw new Error("Document objects require an active run callback.");
    const response = JSON.parse(native(JSON.stringify(request)));
    if (response?.error) throw new Error(response.error);
    return response;
  }

  function queue(edit) {
    if (!active) throw new Error("Document objects require an active run callback.");
    if (history || (edit.op === "history" && edited))
      throw new Error("Run undo or redo as the only edit in a script.");
    edited = true;
    history = edit.op === "history";
    const at = new Error().stack?.split("\n").find(line => line.includes("croffice-user-script:"));
    pending.push({edit, at});
  }

  function search(scope) {
    return {
      findAll(needle) {
        return call({op: "findAll", scope, needle}).map(range);
      },
      replaceAll(needle, replacement) {
        queue({op: "replaceAll", scope, needle, replacement});
      },
    };
  }

  function range(target) {
    const read = () => call({op: "read", ...target});
    function setFormat(format) {
      queue({op: "format", ...target, format: {...format}});
    }
    const font = {};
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
      insertTableAfter(rows, columns) { queue({op: "insertTable", ...target, rows, columns}); },
    });
  }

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

  function story(section, header, kind = "default") {
    const scope = {section, header, kind};
    return Object.freeze({
      ...search(scope),
      getParagraphs: () => call({op: "story", ...scope}).map(paragraph),
      makeIndependent: () => queue({op: "independent", ...scope}),
    });
  }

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
    for (const {edit, at} of pending) {
      try {
        call(edit);
      } catch (error) {
        if (at) error.message += "\n" + at.trim();
        throw error;
      }
    }
    pending.length = 0;
  }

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
          states[name] = {enabled: !!font?.editable && !history, checked: font ? font[name] : false};
        } else throw new RangeError("Unknown command: " + name);
      }
      return states;
    },
    execute(name) {
      if (name === "undo" || name === "redo") {
        if (!commands.getState([name])[name].enabled) throw new Error("History command is unavailable.");
        queue({op: "history", redo: name === "redo"});
      } else {
        if (pending.length) sync();
        const state = commands.getState([name])[name];
        if (!state.enabled) throw new Error("Command is unavailable.");
        doc.getSelection().setFormat({[name]: state.checked !== true});
      }
    },
  });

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
    getCurrentPage() {
      return Object.freeze({...search("page"), number: metadata.page,
        sectionIndex: metadata.section, getRanges: () => call({op: "page"}).map(range)});
    },
    getSelection() {
      return range({id: selection, ...call({op: "selection"})});
    },
    sync,
  });

  function worksheet({index, name}) {
    return Object.freeze({name, getRange(address) {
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
      return Object.freeze({
        read: ({fields = ["values"]} = {}) => call({op: "sheetRead", ...target, fields}),
        setValues: matrix => write("sheetValues", matrix),
        setFormulas: matrix => write("sheetFormulas", matrix),
      });
    }});
  }
  const workbook = Object.freeze({
    commands, sync,
    getWorksheets: () => metadata.sheets.map(worksheet),
    getWorksheet(name) {
      const sheet = metadata.sheets.find(s => s.name === name);
      if (!sheet) throw new RangeError("Unknown worksheet: " + name);
      return worksheet(sheet);
    },
    getActiveWorksheet: () => worksheet(metadata.sheets.find(s => s.index === metadata.section)),
  });
  const entry = Object.freeze({
    async run(callback) {
      if (invoked) throw new Error("Use one run callback per script.");
      invoked = true;
      active = true;
      try {
        await callback(metadata.format === "xlsx" ? workbook : doc);
        if (pending.length) throw new Error("Call doc.sync() to submit pending edits.");
        completed = true;
      } finally {
        active = false;
      }
    },
  });
  return async function invoke(script) {
    await script(Object.freeze(metadata.format === "xlsx" ? {excel: entry, commands} : {word: entry, commands}));
    if (!completed || active || pending.length) throw new Error("Await the run callback before returning.");
  };
})
