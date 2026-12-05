#include "crOffice/picture_loader.h"

#include <algorithm>

#include "base/functional/bind.h"
#include "base/task/single_thread_task_runner.h"
#include "base/task/thread_pool.h"
#include "libcr/svg/svg_decoder.h"

namespace croffice {
namespace {
constexpr int64_t kBudget = 32 * 1024 * 1024;
constexpr int64_t kMaxBitmapPixels = 16 * 1024 * 1024;
}

PictureLoader::PictureLoader(std::shared_ptr<const PackageData> snapshot, std::shared_ptr<const PackageData> imported)
    : snapshot_(std::move(snapshot)), imported_(std::move(imported)) {}
PictureLoader::~PictureLoader() = default;

void PictureLoader::Request(const std::string& part, gfx::Size size, bool svg, Reply reply) {
  if (part.empty() || !snapshot_) return;
  Key key(part, svg);
  auto [it, inserted] = entries_.try_emplace(key);
  auto& entry = it->second;
  entry.last_use = ++clock_;
  if (entry.result) {
    if (reply) std::move(reply).Run(entry.result);
    return;
  }
  if (inserted) entry.size = size;
  if (reply) {
    if (inserted || (entry.prefetch && in_flight_ != key)) visible_.push_back(key);
    entry.prefetch = false;
    entry.listeners.push_back(std::move(reply));
  } else if (inserted) {
    entry.prefetch = true;
    prefetch_.push_back(key);
  }
  // The previous slide still owns its views until the replacement is attached.
  // Defer budget checks until those views have released their images.
  if (!in_flight_ && !start_posted_) {
    start_posted_ = true;
    base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE, base::BindOnce(&PictureLoader::StartNext, weak_.GetWeakPtr()));
  }
}

base::SequenceBound<GifPlayback> PictureLoader::OpenGif(const std::string& part) const {
  return base::SequenceBound<GifPlayback>(
      base::ThreadPool::CreateSequencedTaskRunner({base::TaskPriority::USER_VISIBLE}), snapshot_, part);
}

void PictureLoader::ClearPrefetch() {
  for (const auto& key : prefetch_) {
    auto it = entries_.find(key);
    if (key != in_flight_ && it != entries_.end() && it->second.prefetch && !it->second.result)
      entries_.erase(it);
  }
  prefetch_.clear();
}

int64_t PictureLoader::Available(bool svg, bool prefetch) {
  auto& used = svg ? svg_bytes_ : pixels_;
  const int64_t largest = svg ? libcr::kSvgByteLimit : kMaxBitmapPixels;
  while (!prefetch && kBudget - used < largest) {
    auto oldest = entries_.end();
    for (auto it = entries_.begin(); it != entries_.end(); ++it) {
      const auto& entry = it->second;
      if (it->first.second == svg && entry.result && entry.result->cost && entry.result.use_count() == 1 &&
          (oldest == entries_.end() || entry.last_use < oldest->second.last_use)) oldest = it;
    }
    if (oldest == entries_.end()) break;
    used -= oldest->second.result->cost;
    entries_.erase(oldest);
  }
  return kBudget - used;
}

void PictureLoader::WhenReady(base::OnceClosure resume) {
  if (in_flight_ || start_posted_ || !visible_.empty()) ready_.push_back(std::move(resume));
  else std::move(resume).Run();
}

void PictureLoader::StartNext() {
  start_posted_ = false;
  if (in_flight_) return;
  while (!visible_.empty() || !prefetch_.empty()) {
    const bool prefetch = visible_.empty();
    auto& queue = prefetch ? prefetch_ : visible_;
    auto key = std::move(queue.front());
    queue.pop_front();
    auto it = entries_.find(key);
    if (it == entries_.end() || it->second.result || prefetch != it->second.prefetch) continue;
    auto& entry = it->second;
    std::erase_if(entry.listeners, [](const Reply& reply) { return reply.IsCancelled(); });
    if (!prefetch && entry.listeners.empty()) {
      entries_.erase(it);
      continue;
    }
    const auto available = Available(key.second, prefetch);
    if (!available ||
        (prefetch && available < (key.second ? int64_t{libcr::kSvgByteLimit} : kMaxBitmapPixels))) {
      entries_.erase(it);
      continue;
    }
    in_flight_ = key;
    auto source = imported_ && imported_->parts.contains(key.first) ? imported_ : snapshot_;
    base::ThreadPool::PostTaskAndReplyWithResult(FROM_HERE, {base::TaskPriority::USER_VISIBLE},
        base::BindOnce(&DecodePackagePicture, std::move(source), key.first, entry.size, key.second, available),
        base::BindOnce(&PictureLoader::Finished, weak_.GetWeakPtr(), key, available));
    return;
  }
  auto ready = std::move(ready_);
  for (auto& resume : ready) std::move(resume).Run();
}

void PictureLoader::Finished(const Key& key, int64_t available, DecodedPicture picture) {
  auto& entry = entries_.at(key);
  auto result = std::make_shared<const DecodedPicture>(std::move(picture));
  auto listeners = std::move(entry.listeners);
  const int64_t largest = key.second ? libcr::kSvgByteLimit : kMaxBitmapPixels;
  if (result->cost || available >= largest) {
    (key.second ? svg_bytes_ : pixels_) += result->cost;
    entry.result = result;
    entry.prefetch = false;
  } else {
    entries_.erase(key);  // Retry when views holding decoded pixels have gone.
  }
  for (auto& reply : listeners) std::move(reply).Run(result);
  in_flight_.reset();
  StartNext();
}
}  // namespace croffice
