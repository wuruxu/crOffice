#ifndef CROFFICE_AI_COMMAND_TIMING_H_
#define CROFFICE_AI_COMMAND_TIMING_H_

#include <string_view>

#include "base/atomic_sequence_num.h"
#include "base/logging.h"
#include "base/time/time.h"

namespace croffice {

// Copies identify the same command on the UI, app-server and script sequences.
struct AiCommandTiming {
  int id = 0;
  base::TimeTicks submitted;

  static AiCommandTiming Start() {
    static base::AtomicSequenceNumber sequence;
    return {sequence.GetNext() + 1, base::TimeTicks::Now()};
  }

  base::TimeTicks Mark(std::string_view phase, base::TimeTicks start = {},
                       std::string_view outcome = "ok", base::TimeTicks end = {}) const {
    if (submitted.is_null()) return {};
    if (end.is_null()) end = base::TimeTicks::Now();
    LogDuration(phase, start.is_null() ? base::TimeDelta() : end - start, outcome, end);
    return end;
  }

  void LogDuration(std::string_view phase, base::TimeDelta duration,
                   std::string_view outcome, base::TimeTicks end) const {
    LOG(INFO) << "crOffice AI timing id=" << id << " phase=" << phase
              << " duration_ms=" << duration.InMillisecondsF()
              << " total_ms=" << (end - submitted).InMillisecondsF() << " status=" << outcome;
  }
};

}  // namespace croffice

#endif  // CROFFICE_AI_COMMAND_TIMING_H_
