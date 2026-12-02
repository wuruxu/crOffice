#include "crOffice/qwen_service.h"

#include <atomic>
#include <map>
#include <memory>

#include "base/command_line.h"
#include "base/feature_list.h"
#include "base/functional/bind.h"
#include "base/json/json_writer.h"
#include "base/memory/weak_ptr.h"
#include "base/memory_coordinator/dummy_memory_consumer_registry.h"
#include "base/memory_coordinator/memory_consumer_registry.h"
#include "base/run_loop.h"
#include "base/task/single_thread_task_executor.h"
#include "base/task/thread_pool.h"
#include "base/task/thread_pool/thread_pool_instance.h"
#include "base/threading/sequence_bound.h"
#include "base/threading/thread.h"
#include "crOffice/qwen_inference.h"
#include "crOffice/qwen_page_setup.h"
#include "mojo/core/embedder/embedder.h"
#include "mojo/core/embedder/scoped_ipc_support.h"
#include "mojo/public/cpp/bindings/receiver.h"
#include "mojo/public/cpp/platform/platform_channel.h"
#include "mojo/public/cpp/system/invitation.h"

namespace croffice {
namespace {
class QwenServiceImpl : public mojom::QwenService {
 public:
  QwenServiceImpl(mojo::ScopedMessagePipeHandle pipe, base::FilePath path, base::OnceClosure quit)
      : receiver_(this, mojo::PendingReceiver<mojom::QwenService>(std::move(pipe))),
        inference_(base::ThreadPool::CreateSequencedTaskRunner(
                       {base::MayBlock(), base::TaskPriority::USER_VISIBLE, base::TaskShutdownBehavior::BLOCK_SHUTDOWN}),
                   std::move(path)) {
    receiver_.set_disconnect_handler(std::move(quit));
  }
  ~QwenServiceImpl() override {
    shutting_down_->store(true);
    for (auto& [id, flag] : pending_) flag->store(true);
  }

  void Interpret(uint64_t id, mojom::DocumentKind kind, const std::string& instruction,
                 InterpretCallback reply) override {
    if (!id || instruction.empty() || instruction.size() > 8192 || pending_.size() >= 8 || pending_.contains(id)) {
      std::move(reply).Run(mojom::InferenceStatus::kFailed, {});
      return;
    }
    if (kind == mojom::DocumentKind::kWord) {
      if (auto setup = ReadQwenPageSetup(instruction)) {
        auto json = base::WriteJson(*setup);
        std::move(reply).Run(json ? mojom::InferenceStatus::kOk : mojom::InferenceStatus::kFailed,
                             json.value_or(""));
        return;
      }
    }
    auto cancel = std::make_shared<std::atomic_bool>(false);
    pending_.emplace(id, cancel);
    inference_.AsyncCall(&QwenInference::Interpret).WithArgs(kind, instruction, std::move(cancel)).Then(
        base::BindOnce(&QwenServiceImpl::Completed, weak_.GetWeakPtr(), id, std::move(reply)));
  }

  void WarmUp(mojom::DocumentKind kind) override {
    inference_.AsyncCall(&QwenInference::WarmUp).WithArgs(kind, shutting_down_);
  }

  void Cancel(uint64_t id) override {
    auto it = pending_.find(id);
    if (it != pending_.end()) it->second->store(true);
  }

 private:
  void Completed(uint64_t id, InterpretCallback reply, QwenInference::Reply result) {
    pending_.erase(id);
    std::move(reply).Run(result.first, std::move(result.second));
  }

  mojo::Receiver<mojom::QwenService> receiver_;
  base::SequenceBound<QwenInference> inference_;
  const std::shared_ptr<std::atomic_bool> shutting_down_ = std::make_shared<std::atomic_bool>(false);
  std::map<uint64_t, std::shared_ptr<std::atomic_bool>> pending_;
  base::WeakPtrFactory<QwenServiceImpl> weak_{this};
};
}  // namespace

int RunQwenService() {
  base::ScopedMemoryConsumerRegistry<base::DummyMemoryConsumerRegistry>
      memory_consumer_registry;
  mojo::core::Configuration configuration;
  configuration.is_broker_process = true;
  mojo::core::Init(configuration);
  base::FeatureList::InitInstance("", "");
  const auto& command = *base::CommandLine::ForCurrentProcess();
  auto endpoint = mojo::PlatformChannel::RecoverPassedEndpointFromCommandLine(command);
  if (!endpoint.is_valid()) return 1;
  base::SingleThreadTaskExecutor executor(base::MessagePumpType::IO);
  base::ThreadPoolInstance::CreateAndStartWithDefaultParams("CrOfficeAI");
  base::Thread ipc_thread("CrOfficeAIIPC");
  CHECK(ipc_thread.StartWithOptions(base::Thread::Options(base::MessagePumpType::IO, 0)));
  mojo::core::ScopedIPCSupport ipc(ipc_thread.task_runner(), mojo::core::ScopedIPCSupport::ShutdownPolicy::CLEAN);
  auto pipe = mojo::IncomingInvitation::AcceptIsolated(std::move(endpoint));
  if (pipe.is_valid()) {
    base::RunLoop loop;
    QwenServiceImpl service(std::move(pipe), command.GetSwitchValuePath(kQwenModelSwitch), loop.QuitClosure());
    loop.Run();
  }
  base::ThreadPoolInstance::Get()->Shutdown();
  return 0;
}
}  // namespace croffice
