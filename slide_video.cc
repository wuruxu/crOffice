#include "crOffice/slide_video.h"

#include <algorithm>
#include <utility>

#include "base/functional/bind.h"
#include "base/task/thread_pool.h"
#include "cc/paint/paint_flags.h"
#include "crOffice/engine/package.h"
#include "crOffice/office_document.h"
#include "media/base/video_frame.h"
#include "media/base/video_util.h"
#include "media/filters/memory_data_source.h"
#include "ui/gfx/canvas.h"

namespace croffice {
SlideVideo::SlideVideo(base::RepeatingClosure repaint) : repaint_(std::move(repaint)) {}
SlideVideo::~SlideVideo() = default;

void SlideVideo::Open(std::shared_ptr<const PackageData> source, const SlideVideoClip& clip) {
  if (!source) { OnPlaybackEnded(); return; }
  position_ = start_ = clip.start;
  trim_end_ = clip.trim_end;
  volume_ = clip.volume;
  base::ThreadPool::PostTaskAndReplyWithResult(FROM_HERE, {base::MayBlock(), base::TaskPriority::USER_VISIBLE},
      base::BindOnce([](std::shared_ptr<const PackageData> package, std::string path) -> std::string {
        std::string storage;
        auto* data = package->ReadPart(path, storage);
        if (!data) return {};
        return data == &storage ? std::move(storage) : *data;
      }, std::move(source), clip.part), base::BindOnce(&SlideVideo::Start, weak_.GetWeakPtr()));
}

void SlideVideo::Start(std::string bytes) {
  if (bytes.empty()) { OnPlaybackEnded(); return; }
  player_ = std::make_unique<crplayer::CrMediaPlayer>(this, this, false);
  player_->SetVolume(volume_);
  player_->OpenSource(std::make_unique<media::MemoryDataSource>(std::move(bytes)));
}

std::optional<double> SlideVideo::Progress() const {
  if (!duration_ || *duration_ <= start_) return {};
  return std::clamp((position_ - start_) / (*duration_ - start_), 0., 1.);
}

void SlideVideo::SeekFraction(double fraction) {
  if (!player_ || starting_ || seeking_start_ || finished_ || !Progress()) return;
  end_timer_.Stop();
  player_->Seek(start_ + (*duration_ - start_) * std::clamp(fraction, 0., 1.));
}

void SlideVideo::SetPaused(bool paused) {
  if (paused_ == paused || finished_) return;
  paused_ = paused;
  repaint_.Run();
  if (paused) end_timer_.Stop();
  if (!player_ || starting_ || seeking_start_) return;
  if (paused) player_->Pause();
  else player_->Play();
}

void SlideVideo::OnStateChanged(crplayer::PlayerState state) {
  if (finished_) return;
  if (state == crplayer::PlayerState::kReady && std::exchange(starting_, false)) {
    if (start_.is_positive()) {
      seeking_start_ = true;
      player_->Seek(start_);
    } else if (!paused_) player_->Play();
  } else if (state == crplayer::PlayerState::kPaused && std::exchange(seeking_start_, false)) {
    if (!paused_) player_->Play();
  }
  playing_ = state == crplayer::PlayerState::kPlaying;
  OnTimeChanged(position_);
}

void SlideVideo::OnMetadata(const crplayer::MediaMetadata& metadata) {
  if (!finished_ && metadata.duration.is_positive() && !metadata.duration.is_max()) {
    duration_ = metadata.duration - trim_end_;
    if (start_ >= *duration_) {
      FinishClip();
    } else if (trim_end_.is_positive()) {
      end_ = metadata.duration - trim_end_;
      OnTimeChanged(position_);
    }
  }
  params_.transformation = media::VideoTransformation(static_cast<media::VideoRotation>(metadata.video_rotation),
                                                     metadata.video_mirrored);
}

void SlideVideo::SubmitFrame(scoped_refptr<media::VideoFrame> frame) {
  if (frame && (finished_ || frame->timestamp() < start_ || (end_ && frame->timestamp() >= *end_))) return;
  frame_ = std::move(frame);
  repaint_.Run();
}

void SlideVideo::ClearFrame() { SubmitFrame(nullptr); }
void SlideVideo::OnBufferingChanged(bool buffering) {
  buffering_ = buffering;
  OnTimeChanged(position_);
}

void SlideVideo::OnTimeChanged(base::TimeDelta position) {
  position_ = std::max(start_, position);
  end_timer_.Stop();
  if (!playing_ || paused_ || buffering_ || finished_ || !end_) return;
  if (position_ >= *end_) FinishClip();
  else end_timer_.Start(FROM_HERE, *end_ - position_, this, &SlideVideo::FinishClip);
}

void SlideVideo::FinishClip() {
  if (finished_) return;
  player_->Pause();
  OnPlaybackEnded();
}

void SlideVideo::OnPlaybackEnded() {
  finished_ = true;
  end_timer_.Stop();
  ClearFrame();
}
void SlideVideo::OnPlaybackError(const crplayer::PlayerError&) { OnPlaybackEnded(); }

bool SlideVideo::Paint(gfx::Canvas& canvas, gfx::Size size, bool fit) {
  if (!frame_) return false;
  gfx::Rect destination(size);
  if (fit) {
    auto natural = frame_->natural_size();
    if (params_.transformation.IsOrthogonal()) natural.Transpose();
    destination = media::ComputeLetterboxRegion(destination, natural);
  }
  params_.dest_rect = gfx::RectF(destination);
  renderer_.Paint(frame_, canvas.sk_canvas(), cc::PaintFlags(), params_, nullptr);
  return true;
}
}  // namespace croffice
