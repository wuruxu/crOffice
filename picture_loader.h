#ifndef CROFFICE_PICTURE_LOADER_H_
#define CROFFICE_PICTURE_LOADER_H_

#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "base/functional/callback.h"
#include "base/memory/weak_ptr.h"
#include "base/threading/sequence_bound.h"
#include "crOffice/engine/package.h"

namespace croffice {

// One decoder task at a time per open document. All cache and view callbacks
// live on the UI sequence. Only the immutable package is read by the worker.
class PictureLoader {
 public:
  explicit PictureLoader(std::shared_ptr<const PackageData> snapshot, std::shared_ptr<const PackageData> imported);
  ~PictureLoader();
  using Result = std::shared_ptr<const DecodedPicture>;
  using Reply = base::OnceCallback<void(Result)>;
  void Request(const std::string& part, gfx::Size size, bool svg, Reply reply = {});
  void ClearPrefetch();
  void WhenReady(base::OnceClosure resume);
  base::SequenceBound<GifPlayback> OpenGif(const std::string& part) const;

 private:
  using Key = std::pair<std::string, bool>;
  struct Entry {
    gfx::Size size;
    Result result;
    std::vector<Reply> listeners;
    uint64_t last_use = 0;
    bool prefetch = false;
  };
  void StartNext();
  void Finished(const Key& key, int64_t available, DecodedPicture picture);
  int64_t Available(bool svg, bool prefetch);

  std::shared_ptr<const PackageData> snapshot_, imported_;
  std::map<Key, Entry> entries_;
  std::deque<Key> visible_, prefetch_;
  std::optional<Key> in_flight_;
  std::vector<base::OnceClosure> ready_;
  bool start_posted_ = false;
  uint64_t clock_ = 0;
  int64_t pixels_ = 0, svg_bytes_ = 0;
  base::WeakPtrFactory<PictureLoader> weak_{this};
};

}  // namespace croffice
#endif
