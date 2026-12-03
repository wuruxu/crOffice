#ifndef CROFFICE_CODEX_CLIENT_H_
#define CROFFICE_CODEX_CLIENT_H_

#include <atomic>
#include <memory>
#include <string>

#include "base/functional/callback.h"
#include "base/values.h"
#include "crOffice/ai_command_timing.h"

namespace croffice {

struct CodexReply {
  std::string thread;
  std::string source;
  int error = 0;
};

// One cancellable turn. Only captured document context and the installed SDK are exposed by the
// document tool. Tool calls never receive a pointer to a live editor.
std::shared_ptr<std::atomic_bool> StartCodexTurn(
    AiCommandTiming timing, std::string thread, std::string instruction, base::DictValue context,
    base::OnceCallback<void(std::string)> thread_started, base::OnceCallback<void(CodexReply)> callback);

}  // namespace croffice

#endif  // CROFFICE_CODEX_CLIENT_H_
