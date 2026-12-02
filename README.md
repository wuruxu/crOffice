# crOffice

crOffice 是基于 Chromium Views 和 libcr 的 Linux 桌面 OOXML 编辑器。窗口支持新建 DOCX、打开 DOCX/XLSX/PPTX、编辑、撤销、重做、保存和另存为。也可从命令行传入文件路径。

## 引擎入口

桌面目标为 `//crOffice:crOffice`，原生引擎目标为 `//crOffice:ooxml_engine`。独立应用构建配置在 `root_extra_deps` 中加入 `//crOffice`，编译工具为 `autoninja`。文档读写在应用内的阻塞任务序列执行，输入与撤销在 UI 线程执行。

| 模块 | 职责 |
| --- | --- |
| `engine/package.cc` | 实现 `OfficeDocument::Open` 和 `Write`。读取 ZIP 快照，按 OPC 内容类型、关系类型和目标部件定位文档，检查版本冲突，在目标目录原子替换。 |
| `engine/xml.cc`、`engine/xml_tokens.rs` | C++ 维护可修改的 XML 树和序列化器。词法层通过 CXX 调用 Chromium 已有的 xml-rs，处理编码、命名空间、字符引用、注释和处理指令。 |
| `engine/model.cc`、`office_document.cc` | 连接格式模型与编辑命令。每个编辑片段带有原始来源编号，局部操作和撤销保留片段边界。 |
| `engine/word.cc` | WordprocessingML 正文、表格段落、样式链、字符编辑和段落拆分。 |
| `engine/spreadsheet.cc`、`engine/cell_format.cc` | SpreadsheetML 工作表顺序、单元格样式与保护、数值、共享字符串、公式缓存和显示格式。 |
| `engine/presentation.cc` | PresentationML 页面顺序、占位符位置及 DrawingML 文本段落编辑。 |

## 已实现的格式行为

- **DOCX**。按段落、文字片段和文本节点读写。解析文档默认值、段落与字符样式的 `basedOn` 链，区分样式里的粗体/斜体切换和直接格式里的显式开关。拆段时保留后续文字与书签的位置，把节属性保留在后一个段落。正文和表格段落可编辑，域和部分复杂内容只读。符号字符使用 `w:sym` 指定的字体，编辑相邻文字时保留原符号节点。段落两侧支持以百分之一字符表示的缩进，按段落方向解析起止侧和样式继承。最终视图跳过整行删除修订和隐藏文字，将删除段落标记两侧的正文连排，保留对应 XML。连续表头在续页重复；标记为不可拆分的表格行整体换页，超过一页的部分在显示时裁切。纸页纵向连续滚动，按视口加载段落控件。分页使用纸张、页边距、段落间距、文字度量和独占段落的内嵌 PNG/JPEG 尺寸。显示显式文字颜色和表格单元格底色。表格分别绘制四边，并在共享边上处理相邻单元格的边框冲突。启用 `bidiVisual` 时从右向左排列各列，保留文档中的单元格顺序。表格条件样式按行列条带、首末列、首末行及角格依次覆盖。独立节页面支持正文垂直居中、底端对齐和段落间均匀分布。开启修订后，保存将文本插删、段落拆分、表格行插入和受跟踪的格式修改记在作者 crOffice 名下，可在 Word 审阅。移动修订在目标位置显示，涉及修订的段落只读，保存时保留审阅标记。混排时分别应用拉丁文字和阿拉伯文字的粗体、斜体属性。镜像页边距按页码奇偶交换，装订线计入正文宽度或高度。各节独立使用纸张、页边距、页眉页脚和起始页码，支持首页、奇偶页和页码重新起算。正文按引用编号查找文字脚注，页底为脚注留位，长注可跨页。尾注按引用顺序编号，可在节末或文末只读显示并跨页。按节放置时，设置了 `w:noEndnote` 的节会将尾注顺延至下一个允许显示的节。正文遇到指定 `wrapSquare` 和 `bothSides` 的浮动图片时，可在同一行沿图片两侧续排。页码域支持显式的 `ROMAN` 和 `roman` 格式。含脚注、尾注、移动修订、连续分节、多栏或章节式页码的文档保留已有页码域结果。[Word 段落](https://learn.microsoft.com/en-us/office/open-xml/word/working-with-paragraphs) · [Word 粗体属性](https://learn.microsoft.com/en-us/dotnet/api/documentformat.openxml.wordprocessing.bold)
- **XLSX**。按工作簿中的关系顺序打开工作表。标签页跳过隐藏及深度隐藏工作表，单元格视图跳过隐藏行列。清除内容保留单元格及样式，并移除旧值和字符串类型。合并区域通过左上角单元格编辑，保留覆盖位置的原始单元格与样式。支持修改现有数值、内联字符串和共享字符串。提交输入时检查启用错误提示的整数常量规则、显式列表及引用固定单行或单列区域的列表。区域可以由工作簿名称或工作表局部名称指定，来源可以位于隐藏工作表。下拉菜单和输入校验读取来源的当前值，错误提示按停止、警告、信息三种设置处理。区域来源列表支持尚未写入单元格节点的空白输入格；每个工作簿最多额外展示 4096 个，超过 4096 格的单一校验区域只补首格。编辑共享富文本时，在原字符串表中复制条目，只修改当前单元格的索引。识别可省略的行号和单元格引用，检查 Office 的地址范围及字符串转义规则。公式单元格和显式标记的数组公式结果区域只读。公式单元格显示上次计算的结果，并识别工作簿及单张工作表的打开时重算标志。手动计算模式下，更改输入后保留上次结果，按 F9 可重算当前工作簿内受支持的公式，保存时遵循 `calcOnSave`。`SUM`、`AVERAGE`、`MIN`、`MAX`、`COUNT` 支持混用同一工作簿内的跨表引用、同表引用、区域和标量参数。整列和整行引用按已存储的单元格求值。聚合函数可嵌套并参与四则运算或比较，例如 `=SUM(A1:A3)*2>=MAX(B1:B3)`。比较结果按布尔类型保存，脚本读取时保留该类型。工作表视图支持 `rightToLeft`，列标题、冻结列和单元格按表内方向排列。内置数字格式 11 按 `0.00E+00` 显示科学计数。内置格式 37–40 支持千分位、负数括号和相应的红色显示。数值公式支持单元格引用、四则运算、一元正负号和括号，重算结果可随工作簿保存。设置 `fullPrecision="0"` 后，对可解析的数值格式按显示精度提交输入和重算公式。条件格式支持按单元格引用与数字、文本或逻辑常量的比较结果着色。`cellIs` 的比较值及区间上下限支持同表相对、绝对和混合引用。自定义数据验证可用四则运算和比较表达式检查待提交的值，并随目标位置移动相对引用。工作表视图可通过 `showZeros` 隐藏数值零。`showGridLines` 控制普通区域和冻结窗格的网格线，显式单元格边框独立绘制。停止型数据验证在提交目标单元格时执行。可编辑数值在获得焦点时显示原始值，平时按常用整数、小数、百分比及日期时间格式显示，支持 1900 和 1904 日期系统、多段数值格式中的零值隐藏及累计时长。受保护工作表中的解锁单元格可填写，隐藏公式仅显示结果。[共享字符串](https://learn.microsoft.com/en-us/office/open-xml/spreadsheet/working-with-the-shared-string-table) · [MS-OI29500 单元格地址](https://learn.microsoft.com/en-us/openspecs/office_standards/ms-oi29500/044c2ba4-098b-4b15-b960-3f7f972665df) · [MS-OI29500 字符串转义](https://learn.microsoft.com/en-us/openspecs/office_standards/ms-oi29500/d34ae755-c53f-4a44-a363-c6dd3ee018a4)
- **PPTX**。通过幻灯片列表和关系定位页面。读取幻灯片尺寸，以及文本形状自身、版式或母版提供的位置。矩形表格按图形框、网格列宽和行高定位单元格。文件内定义的表格样式可设置整表、行列条带、首末行列及角格的文字、纯色填充和边框，单元格直接格式优先。页面背景支持从版式和母版继承，通过主题索引解析纯色或线性渐变。项目符号和常见自动编号按段落层级继承。图片项目符号从定义它的部件查找嵌入图片，段落可用 `buNone` 取消继承。文本框和表格单元格支持顺时针、逆时针旋转文字和东亚竖排。项目符号的颜色和字号可独立指定，也可跟随段落的首个文字片段。`a:pPr@rtl` 控制横排文字的基准方向和列表标记的位置。文本框按四侧内边距和垂直对齐位置布局。固定尺寸横排文本框支持分栏、栏间距和从右向左的栏序，同一段落可以跨栏编辑。普通横排文本框支持 `spAutoFit`，编辑后按内容调整形状尺寸并保存。`bodyPr@wrap` 控制自动折行，段内手动换行始终保留。普通文本框和表格中的 DrawingML 段落可编辑，Enter 创建同级段落，Shift+Enter 写入段内换行 `a:br`，字段只读。组内文本按嵌套组合的子坐标系和外部矩形定位，支持缩放、旋转及翻转。文字按母版类别、占位符、列表层级、段落和直接格式继承字体、字号及粗斜体，支持左、中、右对齐、普通两端对齐和主题字体。[演示文稿结构](https://learn.microsoft.com/en-us/office/open-xml/presentation/working-with-presentations) · [幻灯片版式](https://learn.microsoft.com/en-us/office/open-xml/presentation/working-with-slide-layouts)

## 保存与兼容范围

现有文件未编辑时，保存直接复制原始 ZIP 字节。编辑后，从打开时的快照重新定位原 XML 节点，只序列化受影响的部件，再重建 ZIP。其他部件保留原始有效载荷；ZIP 条目元数据、已编辑 XML 的编码和词法形式可能变化。比较目标文件的 SHA-256 后执行替换，crOffice 窗口之间通过目录锁协调。具有 OPC 数字签名的文档以只读方式打开。

包层按 ECMA-376 第二部分处理内容类型和内部关系。三种格式识别 Strict 和 Transitional 的主要命名空间。Word 正文及幻灯片形状遍历支持基本的 `mc:AlternateContent` 分支选择，选中分支中的段落按只读处理。当前实现覆盖上述编辑场景，完整的标记兼容性预处理、Office 扩展和跨应用版式一致性仍需逐项验证。[ECMA-376](https://ecma-international.org/publications-and-standards/standards/ecma-376/) · [微软 ISO/IEC 29500 实现说明](https://learn.microsoft.com/en-us/openspecs/office_standards/ms-oi29500/)

## 用本机 Qwen 编辑

crOffice 将 llama.cpp 和 ggml 的 CPU 后端静态链接到可执行文件。准备 Qwen3.5-4B 的 Q4_K_M 文本 GGUF 权重，启动时指定模型文件。例如：

```sh
out/debian/crOffice --qwen-model=/path/to/Qwen3.5-4B-Q4_K_M.gguf
```

也可以将权重放到可执行文件旁的 `models/croffice-qwen.gguf`，以后直接启动 crOffice。权重单独分发。[Qwen3.5-4B GGUF 模型](https://huggingface.co/ggml-org/Qwen3.5-4B-GGUF/tree/main)

Linux x64 发行包应将 `croffice_qwen_v3` 与 `crOffice` 放在同一目录，并保留可执行权限。AI 子进程在支持 x86-64-v3 的机器上自动执行这个优化版本。较旧的 CPU 或缺少该文件的安装会使用内置通用后端。首次使用 AI 时，日志中的 `Qwen CPU backend` 会显示实际选择。

在 Word 或 Excel 状态栏点击 **用 Qwen 编辑**，输入一条指令，按 Enter。首次打开输入框时，主进程启动同一可执行文件的 `--ai-service` 模式，通过 Mojo 通知子进程预热当前文档类型。子进程复用模型权重，分别缓存 Word 和 Excel 固定系统提示词的推理状态。发送指令后，每条指令在独立上下文中恢复对应前缀并处理用户输入。主进程校验返回的 JSON、编辑目标和文档版本，再调用原生引擎。切换或关闭标签会取消待处理的请求。每次有改动的指令可用 Ctrl+Z 一次撤销，Ctrl+S 保存。

| 场景 | 可试用的指令 | 操作范围 |
| --- | --- | --- |
| Word 文字格式 | 把当前段落中的“属性”加粗 | 在选区、当前段落或当前行内开启或取消粗体、斜体、下划线、删除线和黄色高亮，每次一种格式。 |
| Word 文字替换 | 把当前行中的“第一版”替换为“第二版” | 精确匹配范围内的全部原文，也可以明确要求替换整个范围。 |
| Word 追加文字 | 在当前段落末尾添加“我的时间” | 在所指范围的末尾插入一次，保留原文。 |
| Word 当前页替换 | 当前页面中 'Contents' 改成 ‘我的目录' | 在打开指令框时窗口顶部所在的物理页内，替换全部匹配文字。 |
| Word 页眉页脚文字 | 把文件的页眉修改成 ABCD；把本节偶数页眉中的“草稿”替换为“正式版” | 作用于各节默认页眉、当前节或指定的首页与偶数页版本。“所有页眉”覆盖各节已启用的版本。 |
| Word 页眉页脚格式 | 第一页页眉加粗；把第一页页脚字体改为 Noto，字号 10 磅 | “第一页”指文件首页，“本节首页”取光标所在节。字体与字号可以一次提交和撤销。 |
| Word 节页面设置 | 把页边距设为 5pt；本节改成 A4 横向，上下页边距 2 厘米，左右 2.5 厘米 | 默认修改打开指令框时正在浏览的页面所属节。明确写“全文”或“所有节”时修改各节，一条组合指令只需撤销一次。 |
| Word 页眉页脚距离 | 全文页眉距顶端 12 毫米，页脚距底端 1 厘米 | 修改页眉或页脚与纸张边缘的距离，保留文字、图片和域。 |
| Excel 汇总 | 将 B2 到 B20 的平均值写入 B21 | 在当前工作表指定数据区域和目标单元格。支持 SUM、AVERAGE、MIN、MAX 和 COUNT，结果以公式写入。 |

页面设置支持 A4、Letter、横向、纵向，以及单边、成对或四边页边距。数值支持 pt（磅）、cm（厘米）、mm（毫米）、in（英寸）。例如 `Set the left margin to 0.5 inches`。省略单位时，选择一次单位后整条指令才会应用，已经写明单位的数值沿用原单位。AI 服务直接解析这些页面设置指令。

操作当前段落或当前行时，将光标放在可编辑段落内即可。当前段落包含跨页部分。当前行取打开指令框时光标所在的视觉行，行末追加会保留手动换行符。未指定范围时使用原选区。

## Word JavaScript 脚本

打开 DOCX，在正文中定位光标或选中文字，按 **Ctrl+Alt+J** 选择本机的 UTF-8 `.js` 文件。脚本在独立的 V8 上下文运行，工具栏照常工作。脚本成功返回后，已提交的修改在编辑器里一次生效，可以一次撤销，并用 Ctrl+S 保存。脚本异常或编辑目标已变化时，放弃整个脚本的修改。

```js
await office.word.run(async doc => {
  for (const p of await doc.body.getParagraphs()) {
    if (p.editable && p.text.startsWith("注意")) {
      p.range.setFormat({bold: true, size: 12});
      p.alignment = "left";
    }
  }
  await doc.sync();
});
```

- `doc.body.getParagraphs()` 返回正文直属段落，顺序与文档一致。选区用 `doc.getSelection()` 获取，也可位于可编辑的表格单元格中。
- `p.text`、`p.editable` 和 `p.alignment` 可读。对齐可设为 `left`、`center`、`right` 或 `Justified`。两端对齐读取为 `Justified`，设置时也接受 `justified`。用 `p.range` 访问整段，或用 `p.getRange(start, end)` 访问 UTF-16 半开范围。
- 范围支持读取和设置 `text`，替换或插入单段文字。用 `range.font.bold`、`italic`、`name`、`size` 读写字符格式；混合值返回 `null`，字号单位为磅。对空选区设置字体会修改接下来的输入格式。
- 每个脚本使用一次 `await office.word.run(...)`。写操作按顺序暂存；`await doc.sync()` 后可在同一回调里读到新值。替换文字后重新获取该段落的范围，再按新偏移编辑。已同步的结果在脚本成功结束前仅存在于工作副本。

### 查找、段落格式和页眉页脚

| 脚本接口 | 行为 |
| --- | --- |
| `scope.findAll(text)`、`scope.replaceAll(text, replacement)` | 可用于 `doc.body`、选区、段落范围、当前页和页眉页脚。按字面值区分大小写，在单段内匹配，可跨越字体或颜色不同的文字片段。空替换串会删除匹配文字。正文作用域与 `body.getParagraphs()` 一致。一次脚本的批量替换累计最多增加 16,777,216 个 UTF-16 码元。 |
| `range.font.color`、`highlight`、`strike` | 颜色写成 `"#3366CC"`，删除线使用布尔值。高亮使用 Word 颜色名，例如 `"yellow"` 或 `"darkGreen"`，赋 `null` 或 `"none"` 可清除。读取高亮时，`"none"` 表示没有高亮，`null` 表示选区内格式混合。 |
| `p.setParagraphFormat({...})` | 支持 `leftIndent`、`rightIndent`、`firstLineIndent`、`hangingIndent`、`spaceBefore`、`spaceAfter`，单位为磅。左右侧也可分别用 `leftIndentCharacters`、`rightIndentCharacters` 按字符设置，同一侧每次选择一种单位。首行和悬挂缩进择一设置。`lineSpacing` 为倍数，`lineSpacingPoints` 为固定磅数，择一设置。`keepWithNext` 和 `pageBreakBefore` 为布尔值。用 `p.paragraphFormat` 读取同步后的值。 |
| `doc.getCurrentPage()` | 按启动脚本时窗口顶部对应的物理页取范围，`number` 从 1 开始，`sectionIndex` 从 0 开始。`getRanges()` 返回这一页实际排出的段落片段，包括表格文字，跳过续页重复的表头。脚本执行期间沿用这次分页快照。 |
| `doc.sections[i].getHeader(kind)`、`getFooter(kind)` | `kind` 可为 `"default"`、`"first"` 或 `"even"`，省略时为 `"default"`。用 `getParagraphs()` 访问对应部件，空数组表示没有可访问的段落。直接修改共享部件会影响引用它的各节。调用 `makeIndependent()` 后同步，再获取段落，可创建或分离当前节的部件。分离首页时会启用本节的首页页眉页脚，并保留另一侧原本显示的内容。偶数页的显示遵循文档已有的奇偶页设置。 |

将浏览页内的 Windows 设为黄色高亮和粗体，选区和光标可以在其他页。

```js
await office.word.run(async doc => {
  for (const hit of doc.getCurrentPage().findAll("Windows")) {
    hit.setFormat({bold: true, highlight: "yellow"});
  }
  await doc.sync();
});
```

独立设置第一节的首页页眉，同时替换正文里的多处文字。两项编辑可以一起撤销。

```js
await office.word.run(async doc => {
  const header = doc.sections[0].getHeader("first");
  header.makeIndependent();
  await doc.sync();
  const [p] = header.getParagraphs();
  p.range.text = "It's great tools";
  doc.body.replaceAll("旧名称", "新的产品名称");
  await doc.sync();
});
```

整段赋值适用于普通文本页眉。含页码域或定位制表符时，用 `header.replaceAll("旧标题", "新标题")` 修改相邻文字，可保留域和制表符。操作失败时，窗口会显示原因。语法错误和常规 JavaScript 异常带有脚本文件名和位置，排队的编辑错误会指向发起编辑的那一行。

### 批量读取、页面设置和表格

`doc.body.readParagraphs({fields, offset, limit})` 一次返回一批正文直属段落的数据。可选字段为 `text`、`editable`、`alignment` 和 `paragraphFormat`。索引从零开始，省略分页参数时读取全部。返回的是普通 JS 对象，可用于统计。写入段落仍用 `body.getParagraphs()`。

`section.getPageSetup()` 返回纸张宽高、方向、四边页边距和页眉页脚距离。所有长度均为磅，1 英寸等于 72 磅。写入支持 `left`、`right`、`top`、`bottom`、`header`、`footer`、布尔值 `landscape` 和纸型 `paper`（`"A4"` 或 `"Letter"`）。例如下面的脚本将第一节四边页边距设为 3 厘米，并在选区所在的正文段落后插入一个三行两列的表格。

```js
await office.word.run(async doc => {
  const margin = 3 * 72 / 2.54;
  doc.sections[0].setPageSetup({left: margin, right: margin, top: margin, bottom: margin});
  doc.getSelection().insertTableAfter(3, 2);
  await doc.sync();
});
```

`doc.body.getTables()` 按文档顺序返回表格，包括嵌套表格。插入后先同步再枚举。每张表提供 `rowCount`、`columnCount` 和从零开始的 `getCell(row, column)`。合并格内的坐标会定位到起始格，行首或行尾省略的格返回 `null`。例如下面的语句修改第一张表左上格的第一段，然后用 `doc.sync()` 提交。

```js
doc.body.getTables()[0].getCell(0, 0).getParagraphs()[0].range.text = "项目名称";
```

## Excel JavaScript 脚本

打开 XLSX，按 **Ctrl+Alt+J** 选择本机脚本。一次调用 `office.excel.run()` 对应一次脚本事务。用 `book.getActiveWorksheet()` 获取当前工作表，或用 `book.getWorksheets()` 枚举可见工作表，再用 `book.getWorksheet(name)` 按原名选择。

```js
await office.excel.run(async book => {
  const sheet = book.getActiveWorksheet();
  sheet.getRange("A2:B3").setValues([["001", 12], ["002", 18]]);
  sheet.getRange("B4").setFormulas([["=SUM(B2:B3)"]]);
  await book.sync();
  const result = sheet.getRange("B4").read({fields: ["values", "text", "formulas"]});
  // 在自动计算模式下，result.values[0][0] 为 30。
});
```

- `range.read()` 默认返回 `{values}`。每个请求字段都是与范围同形的二维数组。`values` 包含数字、字符串、布尔值或 `null`。日期按工作簿日期系统返回序列值。空单元格和无可用结果的公式返回 `null`。`text` 使用窗口相同的显示格式。`formulas` 返回带等号的可见公式，其他位置为 `null`。
- `setValues(matrix)` 支持有限数字、字符串、布尔值和清空单元格的 `null`。字符串 `"001"` 和 `"=A1"` 保留原文。`setFormulas(matrix)` 接收以等号开头的公式，计算能力与原生引擎一致。两种写入都要求矩阵与目标范围同形。
- 每次范围调用最多包含 65,536 格，较大的区域可分块处理。写入检查工作表保护、合并格、公式保留区、引擎编辑限制和数据验证。发生错误时整次脚本回滚。脚本成功后可一次撤销，再用 **Ctrl+S** 保存。

## 工具栏命令

在 `run` 回调中通过 `office.commands`、`doc.commands` 或 `book.commands` 访问命令。`getState(names)` 批量返回每个命令的 `enabled`。Word 的 `bold`、`italic` 和 `strike` 还返回 `checked`，选区内混合格式用 `null` 表示。`execute(name)` 切换格式，混合选区第一次切换会统一开启。状态反映最近一次同步后的工作副本。

```js
await office.word.run(async doc => {
  if (doc.commands.getState(["bold"]).bold.enabled) {
    doc.commands.execute("bold");
    await doc.sync();
  }
});
```

Word 和 Excel 均支持 `undo` 和 `redo`，这两个命令必须作为本次脚本唯一的写操作，成功返回后由编辑器执行。命令接口的有效期是一次脚本回调。
