#include "crOffice/transition_sound.h"

#include <atomic>
#include <utility>

#include "base/containers/span.h"
#include "base/functional/bind.h"
#include "base/task/single_thread_task_runner.h"
#include "base/task/thread_pool.h"
#include "crOffice/engine/package.h"
#include "media/audio/audio_io.h"
#include "media/audio/audio_manager.h"
#include "media/audio/wav_audio_handler.h"
#include "media/base/audio_bus.h"
#include "media/audio/audio_device_description.h"
#include "media/base/audio_parameters.h"
#include "media/base/limits.h"

namespace croffice {

class TransitionSound::Output : public media::AudioOutputStream::AudioSourceCallback {
 public:
  Output(std::string bytes, bool loop) : bytes_(std::move(bytes)), loop_(loop) {
    wav_ = media::WavAudioHandler::Create(base::as_byte_span(bytes_));
    if (!wav_ || !wav_->Initialize() || wav_->AtEnd() ||
        wav_->GetNumChannels() > media::limits::kMaxChannels ||
        wav_->GetSampleRate() <= 0 || wav_->GetSampleRate() > media::limits::kMaxSampleRate) return;
    media::AudioParameters params(media::AudioParameters::AUDIO_PCM_LOW_LATENCY,
        media::ChannelLayoutConfig::Guess(wav_->GetNumChannels()),
        wav_->GetSampleRate(), std::max(1, wav_->GetSampleRate() / 100));
    if (!params.IsValid()) return;
    auto* manager = media::AudioManager::Get();
    stream_ = manager->MakeAudioOutputStreamProxy(params, media::AudioDeviceDescription::kDefaultDeviceId);
    if (!stream_) return;
    if (!stream_->Open()) {
      stream_.ExtractAsDangling()->Close();
      return;
    }
    // The device callback may arrive on a different thread. Close on the
    // manager's sequence after the last submitted samples have played.
    close_ = base::BindRepeating(&Output::Close, weak_.GetWeakPtr());
    stream_->SetVolume(1.);
    stream_->Start(this);
  }
  ~Output() override { Close(); }

 private:
  void Close() {
    if (!stream_) return;
    stream_->Stop();
    stream_.ExtractAsDangling()->Close();
    wav_.reset();
    std::string().swap(bytes_);
  }
  void ScheduleClose(base::TimeDelta delay) {
    if (!closing_.exchange(true)) runner_->PostDelayedTask(FROM_HERE, close_, delay);
  }
  int OnMoreData(base::TimeDelta delay, base::TimeTicks, const media::AudioGlitchInfo&,
                 media::AudioBus* dest) override {
    dest->Zero();
    int offset = 0;
    while (offset < dest->frames()) {
      size_t frames = 0;
      if (!wav_->CopyPartialFramesTo(dest, dest->frames() - offset, offset, &frames) || !frames) {
        ScheduleClose(delay + base::Seconds(double(offset) / wav_->GetSampleRate()));
        break;
      }
      offset += static_cast<int>(frames);
      if (wav_->AtEnd()) {
        if (loop_) wav_->Reset();
        else {
          ScheduleClose(delay + base::Seconds(double(offset) / wav_->GetSampleRate()));
          break;
        }
      }
    }
    return dest->frames();
  }
  void OnError(ErrorType) override { ScheduleClose(base::TimeDelta()); }

  std::string bytes_;
  bool loop_;
  std::unique_ptr<media::WavAudioHandler> wav_;
  raw_ptr<media::AudioOutputStream> stream_ = nullptr;
  scoped_refptr<base::SingleThreadTaskRunner> runner_ = base::SingleThreadTaskRunner::GetCurrentDefault();
  base::RepeatingClosure close_;
  std::atomic<bool> closing_{false};
  base::WeakPtrFactory<Output> weak_{this};
};

TransitionSound::TransitionSound() = default;
TransitionSound::~TransitionSound() = default;

void TransitionSound::Stop() {
  weak_.InvalidateWeakPtrs();
  output_.Reset();
}

void TransitionSound::Play(std::shared_ptr<const PackageData> package, const std::string& part, bool loop) {
  Stop();
  if (!package || part.empty() || !media::AudioManager::Get()) return;
  base::ThreadPool::PostTaskAndReplyWithResult(FROM_HERE, {base::MayBlock(), base::TaskPriority::USER_VISIBLE},
      base::BindOnce([](std::shared_ptr<const PackageData> package, std::string part) -> std::string {
        std::string storage;
        auto* bytes = package->ReadPart(part, storage);
        if (!bytes) return {};
        if (bytes == &storage) return storage;
        return *bytes;
      }, std::move(package), part),
      base::BindOnce(&TransitionSound::Start, weak_.GetWeakPtr(), loop));
}

void TransitionSound::Start(bool loop, std::string bytes) {
  if (!bytes.empty())
    output_.emplace(media::AudioManager::Get()->GetTaskRunner(), std::move(bytes), loop);
}

}  // namespace croffice
