#include "crOffice/qwen_inference.h"

#include "crOffice/qwen_edit_check.h"

#include <algorithm>
#include <array>
#include <limits>
#include <string_view>
#include <vector>

#include "base/compiler_specific.h"
#include "base/containers/span.h"
#include "base/logging.h"
#include "base/strings/stringprintf.h"
#include "base/system/sys_info.h"
#include "base/time/time.h"

namespace croffice {
namespace {
using Status = mojom::InferenceStatus;
constexpr int kContext = 4096;
constexpr int kBatch = 256;
constexpr int kMaxOutput = 512;

constexpr char kWordPrompt[] =
    "Translate the user's Word editing request into one JSON object. Interpret paraphrases in any language. "
    "Scope is selection by default, paragraph for the current paragraph, or line for the current visual line. "
    "Scope tells WHERE to search. If the user names text to format, match is that exact text, even when "
    "the scope is implicit. Strip the surrounding quotation marks, including mismatched straight/curly quotes. "
    "For format use match for named text. To format a whole scope, use styleText instead of match: copy the style wording from the request verbatim. "
    "format: enabled=true applies a style; enabled=false removes it. Removing a style preserves the text. "
    "replace: text is the replacement, empty to delete. append: add text once at the end. "
    "Return unsupported for other scopes, ambiguous requests, or multiple operations. Examples:\n"
    "把当前段落中的“Title”改成“新标题” => {\"op\":\"replace\",\"scope\":\"paragraph\",\"match\":\"Title\",\"text\":\"新标题\"}. "
    "把选中内容里的“旧名”替换成“新名” => {\"op\":\"replace\",\"scope\":\"selection\",\"match\":\"旧名\",\"text\":\"新名\"}. "
    "让选中的文字更粗一些 => {\"op\":\"format\",\"scope\":\"selection\",\"styleText\":\"更粗一些\",\"style\":\"bold\",\"enabled\":true}. "
    "把 '标题‘ 改成 粗体 => {\"op\":\"format\",\"scope\":\"selection\",\"match\":\"标题\",\"style\":\"bold\",\"enabled\":true}. "
    "把选区设为“斜体” => {\"op\":\"format\",\"scope\":\"selection\",\"styleText\":\"斜体\",\"style\":\"italic\",\"enabled\":true}. "
    "取消选区加粗 => {\"op\":\"format\",\"scope\":\"selection\",\"styleText\":\"加粗\",\"style\":\"bold\",\"enabled\":false}. "
    "把当前行中的‘属性’加粗 => {\"op\":\"format\",\"scope\":\"line\",\"match\":\"属性\",\"style\":\"bold\",\"enabled\":true}. "
    "在当前段落末尾添加‘我的时间’ => {\"op\":\"append\",\"scope\":\"paragraph\",\"text\":\"我的时间\"}. ";
constexpr char kAreaPrompt[] =
    "Return JSON with target and edit. For headers and footers include sections (first/current/document) "
    "and pages (first/even/default/all). Put the requested operation inside edit. Examples of edit objects: "
    "set assigns all text, replace changes an exact literal, bold applies bold, font sets name and/or point size. "
    "Copy strings without their quotation marks. For font use an empty name or size string if omitted. "
    "本页中‘Old’改成‘新’ => {\"op\":\"replace\",\"match\":\"Old\",\"text\":\"新\"}. "
    "文件的页眉修改成 Example => {\"op\":\"set\",\"text\":\"Example\"}. "
    "首页页眉加粗 => {\"op\":\"bold\"}. "
    "首页页脚字体改为 Arial，字号 12 磅 => {\"op\":\"font\",\"name\":\"Arial\",\"size\":\"12\"}. "
    "Unsupported or ambiguous: {\"op\":\"unsupported\"}.";
constexpr char kSheetPrompt[] =
    "Convert one instruction into one aggregate formula for the active worksheet. "
    "Use op aggregate, function SUM, AVERAGE, MIN, MAX or COUNT, an explicitly specified "
    "A1 range and an explicitly specified single A1 destination target. "
    "Example: 将 B2 到 B20 的和写入 B21 => "
    "{\"op\":\"aggregate\",\"function\":\"SUM\",\"range\":\"B2:B20\",\"target\":\"B21\"}. "
    "For missing addresses, ambiguous, multi-step, cross-sheet or unsupported requests return {\"op\":\"unsupported\"}.";

// Use separate roots so a worksheet request cannot generate a Word operation.
constexpr char kGrammar[] = R"gbnf(
word ::= (format | replace | append | unsupported)
area ::= (area-replace | area-set | area-bold | area-font | unsupported)
area-replace ::= "{" ws "\"op\"" colon "\"replace\"" comma "\"match\"" colon str comma "\"text\"" colon str ws "}"
area-set ::= "{" ws "\"op\"" colon "\"set\"" comma "\"text\"" colon str ws "}"
area-bold ::= "{" ws "\"op\"" colon "\"bold\"" ws "}"
area-font ::= "{" ws "\"op\"" colon "\"font\"" comma "\"name\"" colon str comma "\"size\"" colon str ws "}"
sheet ::= (aggregate | unsupported)
format ::= "{" ws "\"op\"" colon "\"format\"" comma scope comma format-target comma "\"style\"" colon "\"" ("bold" | "italic" | "underline" | "strike" | "yellowHighlight") "\"" comma "\"enabled\"" colon ("true" | "false") ws "}"
format-target ::= "\"match\"" colon nonempty-str | "\"styleText\"" colon nonempty-str
replace ::= "{" ws "\"op\"" colon "\"replace\"" comma scope comma "\"match\"" colon str comma "\"text\"" colon str ws "}"
append ::= "{" ws "\"op\"" colon "\"append\"" comma scope comma "\"text\"" colon str ws "}"
scope ::= "\"scope\"" colon "\"" ("selection" | "paragraph" | "line") "\""
aggregate ::= "{" ws "\"op\"" colon "\"aggregate\"" comma "\"function\"" colon "\"" ("SUM" | "AVERAGE" | "MIN" | "MAX" | "COUNT") "\"" comma "\"range\"" colon "\"" cell (":" cell)? "\"" comma "\"target\"" colon "\"" cell "\"" ws "}"
unsupported ::= "{" ws "\"op\"" colon "\"unsupported\"" ws "}"
cell ::= [A-Z]{1,3} [1-9] [0-9]{0,6}
str ::= "\"" char* "\""
nonempty-str ::= "\"" char+ "\""
char ::= [^"\\\x00-\x1f] | "\\" (["\\/bfnrt] | "u" [0-9a-fA-F]{4})
ws ::= [ \t\r\n]{0,4}
colon ::= ws ":" ws
comma ::= ws "," ws
)gbnf";

bool AppendTokens(const llama_vocab* vocab, std::string_view text, bool special,
                  std::vector<llama_token>& tokens) {
  const size_t start = tokens.size();
  tokens.resize(kContext - kMaxOutput);
  const int n = llama_tokenize(vocab, text.data(), text.size(),
      base::span(tokens).subspan(start).data(), tokens.size() - start, false, special);
  if (n < 0) {
    tokens.resize(start);
    return false;
  }
  tokens.resize(start + n);
  return true;
}

bool Decode(llama_context* ctx, llama_batch_ext* batch, base::span<const llama_token> tokens,
            int position, bool output) {
  llama_batch_ext_clear(batch);
  for (auto token : tokens) {
    const int idx = llama_batch_ext_add_token(batch, 0, token);
    if (idx < 0 || !llama_batch_ext_set_pos(batch, idx, &position)) return false;
    ++position;
  }
  if (output && !llama_batch_ext_set_output_logits(batch, tokens.size() - 1, true)) return false;
  return llama_process(ctx, LLAMA_PROCESS_TYPE_DECODE, batch) == 0;
}

llama_context_ptr NewContext(llama_model* model, std::atomic_bool& cancelled) {
  auto params = llama_context_default_params();
  params.n_ctx = kContext;
  params.n_batch = params.n_ubatch = kBatch;
  params.n_threads = params.n_threads_batch = std::clamp(base::SysInfo::NumberOfProcessors(), 1, 8);
  params.abort_callback = [](void* data) { return static_cast<std::atomic_bool*>(data)->load(); };
  params.abort_callback_data = &cancelled;
  return llama_context_ptr(llama_init_from_model(model, params));
}

llama_token SampleGreedy(llama_context* ctx, llama_sampler* chain, size_t vocab_size,
                         int& grammar_fallbacks) {
  const float* logits = llama_get_logits_ith(ctx, -1);
  if (!logits || !vocab_size) return LLAMA_TOKEN_NULL;
  // SAFETY: llama.cpp returns one contiguous logit per token in the model vocabulary.
  const auto scores = UNSAFE_BUFFERS(base::span(logits, vocab_size));
  const auto best = std::ranges::max_element(scores);
  llama_token_data candidate{static_cast<llama_token>(best - scores.begin()), *best, 0};
  llama_token_data_array single{&candidate, 1, -1, false};
  llama_sampler_apply(llama_sampler_chain_get(chain, 0), &single);
  if (candidate.logit > -std::numeric_limits<float>::infinity()) {
    llama_sampler_accept(chain, candidate.id);
    return candidate.id;
  }
  ++grammar_fallbacks;
  // The full sampler applies the same grammar and accepts the chosen token itself.
  return llama_sampler_sample(chain, ctx, -1);
}
}  // namespace

QwenInference::QwenInference(base::FilePath path) : model_path_(std::move(path)) {
  llama_backend_init();
}

QwenInference::~QwenInference() {
  model_.reset();
  llama_backend_free();
}

Status QwenInference::LoadModel(std::atomic_bool& cancelled) {
  if (cancelled.load()) return Status::kCancelled;
  if (model_) return Status::kOk;
  auto params = llama_model_default_params();
  params.n_gpu_layers = 0;
  params.progress_callback = [](float, void* data) { return !static_cast<std::atomic_bool*>(data)->load(); };
  params.progress_callback_user_data = &cancelled;
  model_.reset(llama_model_load_from_file(model_path_.value().c_str(), params));
  if (!model_) return cancelled.load() ? Status::kCancelled : Status::kModelUnavailable;
  std::array<char, 64> arch{};
  if (llama_model_meta_val_str(model_.get(), "general.architecture", arch.data(), arch.size()) < 0 ||
      std::string_view(arch.data()) != "qwen35") {
    model_.reset();
    return Status::kModelUnavailable;
  }
  return Status::kOk;
}

QwenInference::Prefix& QwenInference::GetPrefix(mojom::DocumentKind kind, bool area) {
  const bool sheet = kind == mojom::DocumentKind::kSheet;
  auto& prefix = area ? area_prefix_ : sheet ? sheet_prefix_ : word_prefix_;
  if (prefix.tokens.empty()) {
    const std::string text = std::string("<|im_start|>system\n") + (area ? kAreaPrompt : sheet ? kSheetPrompt : kWordPrompt) +
                             "<|im_end|>\n<|im_start|>user\n";
    AppendTokens(llama_model_get_vocab(model_.get()), text, true, prefix.tokens);
  }
  return prefix;
}

bool QwenInference::DecodePrefix(llama_context* ctx, llama_batch_ext* batch, Prefix& prefix,
                                 const std::atomic_bool& cancelled) {
  if (prefix.tokens.empty()) return false;
  size_t pos = 0;
  while (pos < prefix.tokens.size()) {
    const auto chunk = base::span(prefix.tokens).subspan(pos).first(
        std::min<size_t>(kBatch, prefix.tokens.size() - pos));
    if (cancelled.load() || !Decode(ctx, batch, chunk, pos, pos + chunk.size() == prefix.tokens.size()))
      return false;
    pos += chunk.size();
  }
  llama_synchronize(ctx);
  if (cancelled.load()) return false;
  // Snapshot sequence 0 before decoding any user tokens. Qwen3.5 needs
  // both attention and recurrent state to continue at the prefix boundary.
  if (prefix.cacheable) {
    const size_t bytes = llama_state_seq_get_size(ctx, 0);
    constexpr size_t kMaxPrefixBytes = 128 * 1024 * 1024;
    if (bytes && bytes <= kMaxPrefixBytes) {
      std::vector<uint8_t> state(bytes);
      if (llama_state_seq_get_data(ctx, state.data(), bytes, 0) == bytes)
        prefix.state = std::move(state);
    }
    prefix.cacheable = !prefix.state.empty();
  }
  return true;
}

void QwenInference::WarmUp(mojom::DocumentKind kind, std::shared_ptr<std::atomic_bool> cancelled) {
  const auto start = base::TimeTicks::Now();
  if (LoadModel(*cancelled) != Status::kOk) return;
  auto& prefix = GetPrefix(kind);
  if (!prefix.state.empty() || !prefix.cacheable || cancelled->load()) return;
  auto ctx = NewContext(model_.get(), *cancelled);
  if (!ctx) return;
  llama_batch_ext_ptr batch(llama_batch_ext_init(ctx.get()));
  if (batch && DecodePrefix(ctx.get(), batch.get(), prefix, *cancelled)) {
    LOG(INFO) << "Qwen timing: warmup_ms=" << (base::TimeTicks::Now() - start).InMilliseconds()
              << " prefix_tokens=" << prefix.tokens.size() << " state_bytes=" << prefix.state.size();
  }
}

QwenInference::Reply QwenInference::Interpret(mojom::DocumentKind kind, std::string instruction,
                                              std::shared_ptr<std::atomic_bool> cancelled) {
  const auto request_start = base::TimeTicks::Now();
  const Status status = LoadModel(*cancelled);
  if (status != Status::kOk) return {status, {}};
  const bool sheet = kind == mojom::DocumentKind::kSheet;
  const auto* vocab = llama_model_get_vocab(model_.get());
  const auto area = sheet ? std::nullopt : FindQwenArea(instruction);
  auto& prefix = GetPrefix(kind, area.has_value());
  auto prompt = prefix.tokens;
  // Tokenize user content separately so literal chat delimiters remain ordinary text.
  if (prompt.empty() || !AppendTokens(vocab, instruction, false, prompt) ||
      !AppendTokens(vocab, "<|im_end|>\n<|im_start|>assistant\n<think>\n\n</think>\n\n", true, prompt))
    return {Status::kFailed, {}};
  auto ctx = NewContext(model_.get(), *cancelled);
  if (!ctx) return {Status::kFailed, {}};
  llama_batch_ext_ptr batch(llama_batch_ext_init(ctx.get()));
  llama_sampler_ptr sampler(llama_sampler_chain_init(llama_sampler_chain_default_params()));
  std::string area_grammar;
  if (area) {
    // Fix the selector tokens to the scope explicitly present in the request.
    // Real page numbers, section indices and package paths stay in the editor.
    area_grammar = kGrammar;
    area_grammar += R"(request ::= "{" ws "\"target\"" colon )";
    auto literal = [&](const char* name) {
      area_grammar += base::StringPrintf("\"\\\"%s\\\"\"", name);
    };
    literal(area->PartName());
    if (area->part != QwenArea::Part::kPage) {
      area_grammar += R"( comma "\"sections\"" colon )";
      literal(area->SectionName());
      area_grammar += R"( comma "\"pages\"" colon )";
      literal(area->PagesName());
    }
    area_grammar += R"( comma "\"edit\"" colon )";
    area_grammar += QwenAreaGrammarRoot(instruction);
    area_grammar += " ws \"}\"\n";
  }
  llama_sampler_ptr grammar(llama_sampler_init_grammar(vocab, area ? area_grammar.c_str() : kGrammar,
                                                        area ? "request" : sheet ? "sheet" : "word"));
  if (!batch || !sampler || !grammar) return {Status::kFailed, {}};
  llama_sampler_chain_add(sampler.get(), grammar.release());
  llama_sampler_chain_add(sampler.get(), llama_sampler_init_greedy());
  LOG(INFO) << "Qwen timing: starting prefill, prompt_tokens=" << prompt.size()
            << " setup_ms=" << (base::TimeTicks::Now() - request_start).InMilliseconds();
  const auto prefill_start = base::TimeTicks::Now();
  bool cache_hit = false;
  if (!prefix.state.empty()) {
    cache_hit = llama_state_seq_set_data(ctx.get(), prefix.state.data(), prefix.state.size(), 0) ==
                prefix.state.size();
    if (!cache_hit) {
      llama_memory_clear(llama_get_memory(ctx.get()), true);
      std::vector<uint8_t>().swap(prefix.state);
      prefix.cacheable = false;
    }
  }
  size_t pos = cache_hit ? prefix.tokens.size() : 0;
  if (!cache_hit && prefix.cacheable) {
    if (!DecodePrefix(ctx.get(), batch.get(), prefix, *cancelled))
      return {cancelled->load() ? Status::kCancelled : Status::kFailed, {}};
    pos = prefix.tokens.size();
  }
  while (pos < prompt.size()) {
    const auto chunk = base::span(prompt).subspan(pos).first(std::min<size_t>(prompt.size() - pos, kBatch));
    if (cancelled->load() ||
        !Decode(ctx.get(), batch.get(), chunk, pos, pos + chunk.size() == prompt.size())) {
      LOG(INFO) << "Qwen timing: prefill " << (cancelled->load() ? "cancelled" : "failed")
                << " completed_prompt_tokens=" << pos
                << " prefill_ms=" << (base::TimeTicks::Now() - prefill_start).InMilliseconds();
      return {cancelled->load() ? Status::kCancelled : Status::kFailed, {}};
    }
    pos += chunk.size();
  }
  // Finish queued prompt computation before attributing time to sampling.
  llama_synchronize(ctx.get());
  LOG(INFO) << "Qwen timing: prefill_ms=" << (base::TimeTicks::Now() - prefill_start).InMilliseconds()
            << " cached_prefix_tokens=" << (cache_hit ? prefix.tokens.size() : 0)
            << " decoded_prompt_tokens=" << prompt.size() - (cache_hit ? prefix.tokens.size() : 0);
  const size_t vocab_size = llama_vocab_n_tokens(vocab);
  int grammar_fallbacks = 0;
  std::string json;
  int output_tokens = 0;
  base::TimeTicks first_token, last_token;
  bool finished = false;
  while (output_tokens < kMaxOutput && !cancelled->load()) {
    const llama_token token = SampleGreedy(ctx.get(), sampler.get(), vocab_size, grammar_fallbacks);
    if (token == LLAMA_TOKEN_NULL) break;
    if (llama_vocab_is_eog(vocab, token)) {
      finished = true;
      break;
    }
    std::array<char, 4096> piece;
    const int n = llama_token_to_piece(vocab, token, piece.data(), piece.size(), 0, false);
    if (n <= 0 || json.size() + n > 16384) break;
    json.append(piece.data(), n);
    last_token = base::TimeTicks::Now();
    ++output_tokens;
    if (output_tokens == 1) {
      first_token = last_token;
      LOG(INFO) << "Qwen timing: first_token_ms=" << (first_token - request_start).InMilliseconds();
    }
    if (!Decode(ctx.get(), batch.get(), base::span_from_ref(token), pos++, true)) break;
  }
  const auto generation_interval = last_token - first_token;
  LOG(INFO) << "Qwen timing: " << (finished ? "finished" : cancelled->load() ? "cancelled" : "failed")
            << " output_tokens=" << output_tokens << " grammar_fallbacks=" << grammar_fallbacks
            << " generation_tokens_per_s="
            << (output_tokens > 1 && generation_interval.is_positive()
                    ? base::StringPrintf("%.2f", (output_tokens - 1) / generation_interval.InSecondsF())
                    : "n/a")
            << " total_ms=" << (base::TimeTicks::Now() - request_start).InMilliseconds();
  if (finished) return {Status::kOk, std::move(json)};
  return {cancelled->load() ? Status::kCancelled : Status::kFailed, {}};
}

}  // namespace croffice
