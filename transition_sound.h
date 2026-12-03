#ifndef CROFFICE_TRANSITION_SOUND_H_
#define CROFFICE_TRANSITION_SOUND_H_

#include <memory>
#include <string>

#include "base/memory/weak_ptr.h"
#include "base/threading/sequence_bound.h"

namespace croffice {

struct PackageData;

class TransitionSound {
 public:
  TransitionSound();
  ~TransitionSound();
  void Play(std::shared_ptr<const PackageData> package, const std::string& part, bool loop);
  void Stop();

 private:
  class Output;
  void Start(bool loop, std::string bytes);
  base::SequenceBound<Output> output_;
  base::WeakPtrFactory<TransitionSound> weak_{this};
};

}  // namespace croffice
#endif
