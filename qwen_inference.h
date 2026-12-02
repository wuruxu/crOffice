#ifndef CROFFICE_QWEN_INFERENCE_H_
#define CROFFICE_QWEN_INFERENCE_H_

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "base/files/file_path.h"
#include "crOffice/qwen_service.mojom.h"
#include "crOffice/third_party/llama_cpp/src/include/llama-cpp.h"

namespace croffice {

// Owned by a single inference sequence in the child process.
class QwenInference {
 public:
  explicit QwenInference(base::FilePath model_path);
  ~QwenInference();

  void WarmUp(mojom::DocumentKind kind, std::shared_ptr<std::atomic_bool> cancelled);
  using Reply = std::pair<mojom::InferenceStatus, std::string>;
  Reply Interpret(mojom::DocumentKind kind, std::string instruction,
                  std::shared_ptr<std::atomic_bool> cancelled);

 private:
  struct Prefix {
    std::vector<llama_token> tokens;
    std::vector<uint8_t> state;
    bool cacheable = true;
  };

  mojom::InferenceStatus LoadModel(std::atomic_bool& cancelled);
  Prefix& GetPrefix(mojom::DocumentKind kind, bool area = false);
  bool DecodePrefix(llama_context* ctx, llama_batch_ext* batch, Prefix& prefix,
                    const std::atomic_bool& cancelled);

  Prefix word_prefix_;
  Prefix area_prefix_;
  Prefix sheet_prefix_;
  base::FilePath model_path_;
  llama_model_ptr model_;
};

}  // namespace croffice

#endif  // CROFFICE_QWEN_INFERENCE_H_
