#ifndef CROFFICE_CODEX_CLIENT_H_
#define CROFFICE_CODEX_CLIENT_H_

#include <atomic>
#include <memory>
#include <string>

#include "base/functional/callback.h"
#include "base/threading/sequence_bound.h"
#include "base/values.h"
#include "crOffice/ai_command_timing.h"

namespace croffice {

struct CodexReply {
  std::string thread;
  std::string source;
  int error = 0;
};

// Owned by one editor tab. All transport state lives on its worker sequence.
class CodexClient {
 public:
  CodexClient();
  ~CodexClient();
  void Reset();
  std::shared_ptr<std::atomic_bool> StartTurn(
      AiCommandTiming timing, std::string thread, std::string instruction, base::DictValue context,
      base::OnceCallback<void(std::string)> thread_started, base::OnceCallback<void(CodexReply)> callback);

 private:
  class Server;
  base::SequenceBound<Server> server_;
};

}  // namespace croffice

#endif  // CROFFICE_CODEX_CLIENT_H_
