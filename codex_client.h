#ifndef CROFFICE_CODEX_CLIENT_H_
#define CROFFICE_CODEX_CLIENT_H_

#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include "base/functional/callback.h"
#include "base/threading/sequence_bound.h"
#include "base/values.h"
#include "crOffice/ai_command_timing.h"

namespace croffice {

class DocumentReference;
struct OfficeCodexOptions;
using CodexThreadStarted = base::OnceCallback<void(std::string, OfficeCodexOptions)>;

struct CodexModelInfo {
  std::string model, name, default_effort;
  std::vector<std::string> efforts;
};

struct CodexModelList {
  std::vector<CodexModelInfo> models;
  std::string default_model, configured_effort;
};

struct CodexReply {
  std::string thread;
  std::string source;
  std::string reason;
  int error = 0;
};

// Posted to the initiating tab for a command or search in the current turn.
using CodexToolActivity = base::RepeatingCallback<void(int label, std::string detail, bool completed)>;

// Owned by one editor tab. All transport state lives on its worker sequence.
class CodexClient {
 public:
  CodexClient();
  ~CodexClient();
  void Reset();
  static void ResolveOptions(OfficeCodexOptions options, base::OnceCallback<void(OfficeCodexOptions)> reply);
  static void ListModels(base::OnceCallback<void(CodexModelList)> reply);
  std::shared_ptr<std::atomic_bool> StartTurn(
      AiCommandTiming timing, std::string thread, std::string instruction, base::DictValue context,
      std::shared_ptr<const DocumentReference> reference,
      CodexThreadStarted thread_started, CodexToolActivity activity,
      base::OnceCallback<void(CodexReply)> callback);

 private:
  class Server;
  base::SequenceBound<Server> server_;
};

}  // namespace croffice

#endif  // CROFFICE_CODEX_CLIENT_H_
