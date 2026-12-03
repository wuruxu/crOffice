// xml-rs handles XML encoding, entity decoding and namespace resolution.
// Only lexical events cross this boundary. Office semantics live in C++.
use std::collections::VecDeque;
use xml::namespace::Namespace;
use xml::reader::{ParserConfig, XmlEvent};

#[cxx::bridge(namespace = "croffice::xml")]
mod ffi {
    #[derive(Default)]
    struct Attribute {
        name: String,
        uri: String,
        value: String,
    }

    #[derive(Default)]
    struct Token {
        name: String,
        uri: String,
        text: String,
        attrs: Vec<Attribute>,
        parent: usize,
    }

    struct RowBody {
        begin: usize,
        end: usize,
    }

    struct CellEnds {
        // Exclusive ends of r, s, t and v in the row's UTF-8 buffer.
        // A missing <v> uses u32::MAX; an empty <v/> uses the current end.
        offsets: [u32; 4],
    }

    #[derive(Default)]
    struct PlainRow {
        bytes: Vec<u8>,
        cells: Vec<CellEnds>,
    }

    unsafe extern "C++" {
        include!("crOffice/engine/xml_row_sink.h");
        type WorksheetRowSink;
        #[cxx_name = "Accept"]
        fn accept(self: &WorksheetRowSink, tokens: &[Token], prefix: PlainRow) -> bool;
    }

    extern "Rust" {
        fn worksheet_index(input: &[u8], budget: usize, count: &mut usize, rows: &mut Vec<RowBody>) -> Vec<Token>;
        fn worksheet_open(
            input: &[u8],
            budget: usize,
            count: &mut usize,
            sink: &WorksheetRowSink,
        ) -> Vec<Token>;
        fn worksheet_metadata(input: &[u8], budget: usize, count: &mut usize) -> Vec<Token>;
        fn worksheet_rows(input: &[u8], budget: usize, sink: &WorksheetRowSink) -> bool;
        fn tokenize(input: &[u8], budget: usize, depth_exceeded: &mut bool) -> Vec<Token>;
    }
}

fn tokenize(input: &[u8], budget: usize, depth_exceeded: &mut bool) -> Vec<ffi::Token> {
    *depth_exceeded = false;
    scan(input, budget.min(400_000), Mode::Full, None, None, depth_exceeded)
        .map_or_else(Vec::new, |(tokens, _)| tokens)
}

#[derive(Clone, Copy, PartialEq)]
enum Mode {
    Full,
    Metadata,
    Index,
    Rows,
    Open,
}

// Only byte-addressable UTF-8 worksheets use the index. The ordinary XML
// reader handles other encodings and uncommon lexical forms without slicing.
struct RowIndex<'a> {
    source: &'a str,
    rows: &'a mut Vec<ffi::RowBody>,
    opening: String,
    closing: String,
}

impl RowIndex<'_> {
    fn skip_body(&mut self, name: &xml::name::OwnedName, remaining: &mut &[u8]) -> Option<()> {
        // xml-rs has consumed the opening tag. Leave the closing tag for it
        // so that its element and namespace stacks remain synchronized.
        let begin = self.source.len() - remaining.len();
        let consumed = self.source.get(..begin)?;
        if !consumed.ends_with('>') { return None; }
        let mut end = begin;
        if !consumed.ends_with("/>") {
            self.opening.clear();
            self.opening.push('<');
            self.opening.push_str(&name.borrow().to_repr());
            self.closing.clear();
            self.closing.push_str("</");
            self.closing.push_str(&self.opening[1..]);
            self.closing.push('>');

            let text = self.source.get(begin..)?;
            let length = text.find(self.closing.as_str())?;
            let body = &text[..length];
            // A comment, CDATA section, PI or nested namesake can contain a
            // matching delimiter. Use the regular parser for these forms.
            if body.contains("<!") || body.contains("<?") || body.contains(self.opening.as_str()) {
                return None;
            }
            end += length;
            *remaining = &remaining[length..];
        }
        self.rows.push(ffi::RowBody { begin, end });
        Some(())
    }
}

fn worksheet_index(input: &[u8], budget: usize, count: &mut usize, rows: &mut Vec<ffi::RowBody>) -> Vec<ffi::Token> {
    let Ok(source) = std::str::from_utf8(input) else { return vec![]; };
    let index = RowIndex { source, rows, opening: String::new(), closing: String::new() };
    match scan(input, budget, Mode::Index, None, Some(index), &mut false) {
        Some((tokens, nodes)) => { *count = nodes; tokens }
        None => { rows.clear(); vec![] }
    }
}

fn worksheet_metadata(input: &[u8], budget: usize, count: &mut usize) -> Vec<ffi::Token> {
    match scan(input, budget, Mode::Metadata, None, None, &mut false) {
        Some((tokens, nodes)) => {
            *count = nodes;
            tokens
        }
        None => vec![],
    }
}

// Emit each row while retaining worksheet metadata, including elements after
// sheetData. The model can resolve merges and protection before consuming rows.
fn worksheet_open(
    input: &[u8],
    budget: usize,
    count: &mut usize,
    sink: &ffi::WorksheetRowSink,
) -> Vec<ffi::Token> {
    match scan(input, budget, Mode::Open, Some(sink), None, &mut false) {
        Some((tokens, nodes)) => {
            *count = nodes;
            tokens
        }
        None => vec![],
    }
}

fn worksheet_rows(input: &[u8], budget: usize, sink: &ffi::WorksheetRowSink) -> bool {
    scan(input, budget, Mode::Rows, Some(sink), None, &mut false).is_some()
}

// Probe at most one <c> and its optional <v>. Keep the original events until
// the closing tag: if the cell is richer, the normal reader replays them.
fn pull<'a>(
    parser: &mut impl Iterator<Item = xml::reader::Result<XmlEvent>>,
    pending: &'a mut VecDeque<XmlEvent>,
) -> Option<&'a XmlEvent> {
    pending.push_back(parser.next()?.ok()?);
    pending.back()
}

// None indicates an error; zero leaves any lookahead queued for fallback.
// On success the result counts the same start and text events as the token path.
fn pack_cell(
    start: &XmlEvent,
    parser: &mut impl Iterator<Item = xml::reader::Result<XmlEvent>>,
    pending: &mut VecDeque<XmlEvent>,
    sheet_uri: &str,
    parent_ns: &Namespace,
    row: &mut ffi::PlainRow,
) -> Option<usize> {
    let XmlEvent::StartElement { name, attributes, namespace } = start else {
        return Some(0);
    };
    if name.local_name != "c"
        || name.namespace.as_deref() != Some(sheet_uri)
        || namespace != parent_ns
    {
        return Some(0);
    }
    let mut fields = [""; 4];
    for attr in attributes {
        if attr.name.namespace.is_some() {
            return Some(0);
        }
        let i = match attr.name.local_name.as_str() {
            "r" => 0,
            "s" => 1,
            "t" => 2,
            _ => return Some(0),
        };
        fields[i] = &attr.value;
    }
    let mut nodes = 1;
    match pull(parser, pending)? {
        XmlEvent::EndElement { .. } => {}
        XmlEvent::StartElement { name, attributes, namespace }
            if name.local_name == "v" && name.namespace.as_deref() == Some(sheet_uri)
                && attributes.is_empty() && namespace == parent_ns =>
        {
            nodes += 1;
            match pull(parser, pending)? {
                XmlEvent::EndElement { .. } => {}
                XmlEvent::Characters(_) | XmlEvent::Whitespace(_) | XmlEvent::CData(_) => {
                    nodes += 1;
                    if !matches!(pull(parser, pending)?, XmlEvent::EndElement { .. }) {
                        return Some(0);
                    }
                }
                _ => return Some(0),
            }
            if !matches!(pull(parser, pending)?, XmlEvent::EndElement { .. }) {
                return Some(0);
            }
        }
        _ => return Some(0),
    }
    if let Some(XmlEvent::Characters(s) | XmlEvent::Whitespace(s) | XmlEvent::CData(s)) =
        pending.get(1)
    {
        fields[3] = s;
    }
    let mut offsets = [0; 4];
    for (field, offset) in fields.iter().zip(&mut offsets) {
        row.bytes.extend_from_slice(field.as_bytes());
        *offset = u32::try_from(row.bytes.len()).ok()?;
        if *offset == u32::MAX {
            return None;
        }
    }
    if nodes == 1 {
        offsets[3] = u32::MAX;
    }
    row.cells.push(ffi::CellEnds { offsets });
    pending.clear();
    Some(nodes)
}

fn scan(
    input: &[u8],
    budget: usize,
    mode: Mode,
    sink: Option<&ffi::WorksheetRowSink>,
    mut index: Option<RowIndex<'_>>,
    depth_exceeded: &mut bool,
) -> Option<(Vec<ffi::Token>, usize)> {
    let parser = ParserConfig::new()
        .ignore_comments(false)
        .max_name_length(4096)
        .max_attributes(1024)
        .max_attribute_length(1 << 20)
        .max_entity_expansion_length(1024)
        .max_entity_expansion_depth(2)
        .create_reader(input);
    let mut tokens = vec![ffi::Token::default()];
    let mut stack: Vec<(usize, Namespace)> = Vec::new();
    // Indices 0 and 1 stand for the document and the row itself in callbacks.
    let mut row_tokens = vec![ffi::Token::default(), ffi::Token::default()];
    let mut roots = 0;
    let mut count = 1;
    let mut sheet_uri = String::new();
    let mut sheet_data = false;
    let mut in_row = false;
    let mut parser = parser.into_iter();
    let mut pending = VecDeque::new();
    let mut prefix = ffi::PlainRow::default();
    let mut prefix_nodes = 0;
    loop {
        let event = if let Some(event) = pending.pop_front() {
            event
        } else {
            let event = parser.next()?.ok()?;
            if mode == Mode::Open && in_row && stack.len() == 3 && row_tokens.len() == 2
                && matches!(event, XmlEvent::StartElement { .. })
            {
                let nodes = pack_cell(
                    &event, &mut parser, &mut pending, &sheet_uri, &stack.last()?.1, &mut prefix,
                )?;
                if nodes != 0 {
                    count += nodes;
                    prefix_nodes += nodes;
                    if count > budget || prefix_nodes + 2 > 400_000 {
                        return None;
                    }
                    continue;
                }
            }
            event
        };
        let mut element = false;
        let mut token =
            ffi::Token { parent: stack.last().map_or(0, |p| p.0), ..Default::default() };
        match event {
            XmlEvent::StartElement { name, attributes, namespace } => {
                if stack.is_empty() {
                    roots += 1;
                }
                if stack.len() >= 128 {
                    *depth_exceeded = true;
                    return None;
                }
                if namespace.0.len() > 256 || roots > 1 {
                    return None;
                }
                if mode != Mode::Full {
                    let uri = name.namespace.as_deref().unwrap_or("");
                    match stack.len() {
                        0 if name.local_name == "worksheet"
                            && (uri
                                == "http://schemas.openxmlformats.org/spreadsheetml/2006/main"
                                || uri == "http://purl.oclc.org/ooxml/spreadsheetml/main") =>
                        {
                            sheet_uri = uri.to_owned()
                        }
                        1 => {
                            sheet_data = !sheet_uri.is_empty()
                                && uri == sheet_uri
                                && name.local_name == "sheetData"
                        }
                        2 => in_row = sheet_data && uri == sheet_uri && name.local_name == "row",
                        _ => {}
                    }
                    if mode == Mode::Index && in_row && stack.len() == 2 {
                        index.as_mut()?.skip_body(&name, parser.source_mut())?;
                    }
                    if in_row && stack.len() == 2 && mode == Mode::Rows {
                        token.parent = 0;
                    }
                }
                element = true;
                let keep = match mode {
                    Mode::Full | Mode::Open => true,
                    Mode::Rows => in_row,
                    Mode::Metadata | Mode::Index => !in_row || stack.len() == 2,
                };
                if keep {
                    token.name = name.borrow().to_repr();
                    token.uri = name.namespace.unwrap_or_default();
                    for a in attributes {
                        token.attrs.push(ffi::Attribute {
                            name: a.name.borrow().to_repr(),
                            uri: a.name.namespace.unwrap_or_default(),
                            value: a.value,
                        });
                    }
                    for (prefix, uri) in &namespace {
                        if prefix == "xml"
                            || prefix == "xmlns"
                            || stack.last().and_then(|p| p.1.get(prefix)).unwrap_or("") == uri
                        {
                            continue;
                        }
                        token.attrs.push(ffi::Attribute {
                            name: if prefix.is_empty() {
                                "xmlns".into()
                            } else {
                                format!("xmlns:{prefix}")
                            },
                            uri: "http://www.w3.org/2000/xmlns/".into(),
                            value: uri.into(),
                        });
                    }
                }
                let index = if mode == Mode::Open && in_row {
                    if stack.len() == 2 { 1 } else { row_tokens.len() }
                } else {
                    tokens.len()
                };
                stack.push((index, namespace));
            }
            XmlEvent::EndElement { .. } => {
                if in_row && stack.len() == 3 {
                    if mode == Mode::Rows {
                        if !sink?.accept(&tokens, ffi::PlainRow::default()) {
                            return None;
                        }
                        tokens.truncate(1);
                    }
                    if mode == Mode::Open {
                        if !sink?.accept(&row_tokens, std::mem::take(&mut prefix)) {
                            return None;
                        }
                        row_tokens.truncate(2);
                        prefix_nodes = 0;
                    }
                    in_row = false;
                }
                stack.pop();
                continue;
            }
            XmlEvent::Characters(s) | XmlEvent::Whitespace(s) | XmlEvent::CData(s) => {
                token.text = s
            }
            XmlEvent::Comment(s) => {
                token.name = "#comment".into();
                token.text = s;
            }
            XmlEvent::ProcessingInstruction { name, data } => {
                token.name = format!("?{name}");
                token.text = data.unwrap_or_default();
            }
            XmlEvent::StartDocument { encoding, version, .. } => {
                if mode == Mode::Index && (!encoding.eq_ignore_ascii_case("UTF-8")
                    || version != xml::common::XmlVersion::Version10) { return None; }
                continue;
            }
            XmlEvent::EndDocument if roots == 1 && stack.is_empty() => {
                return Some((tokens, count))
            }
            _ => return None,
        }
        if count >= budget {
            return None;
        }
        count += 1;
        // Retain row placeholders in metadata, including their order among
        // extensions.
        if (mode == Mode::Rows && !in_row)
            || (matches!(mode, Mode::Metadata | Mode::Index) && in_row && (stack.len() > 3 || !element))
        {
            continue;
        }
        let destination = if mode == Mode::Open && in_row && (stack.len() > 3 || !element) {
            &mut row_tokens
        } else {
            &mut tokens
        };
        if destination.len() + prefix_nodes >= 400_000 {
            return None;
        }
        destination.push(token);
    }
}
