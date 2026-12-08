#pragma once
// TTML subtitle timeline -> media-clock anchoring, extracted from
// CMmtTlvSplitter so the exact same per-program calibration/resync logic can
// be replayed by offline diagnostic tools (see tools/) without pulling in
// DirectShow/COM.
//
// Time values are 100ns units (DirectShow REFERENCE_TIME convention), passed
// as plain int64_t so this header has no DirectShow dependency.
#include <cstdint>
#include <mutex>

class SubtitleTimingResolver {
public:
    // awaitProgramStart mirrors the caller's "we already know we'll need a
    // fresh EIT before trusting cues" decision (e.g. seeking to pos > 0).
    void Reset(bool awaitProgramStart = false);

    // Returns the previous program-start value (-1 if none was known), so the
    // caller can log a change the same way CMmtTlvSplitter did. programId
    // identifies the program ((service_id << 16) | event_id): each program's
    // TTML has its own time base, and two programs can share a start time (a
    // recording that switched channels between programs that both began on
    // the hour), so a change of either one recalibrates.
    int64_t OnProgramStart(int64_t programStartRt, uint32_t programId);
    void OnNtpAnchor(int64_t ntpRt, int64_t ntpMediaRt);

    bool AwaitingProgramStart() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_awaitProgramStart;
    }
    void SetAwaitingProgramStart(bool wait) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_awaitProgramStart = wait;
    }
    bool AwaitingNtp() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_awaitNtp;
    }
    void SetAwaitingNtp(bool wait) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_awaitNtp = wait;
    }

    int64_t ProgramStart() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_programStartRt;
    }

    // programStart + ttmlTime (or ttmlTime alone if programStart isn't known yet).
    int64_t SourceTime(int64_t ttmlTime) const;

    // Resolves (and, at most once per program/resync, recalibrates) the
    // offset mapping subtitle source time -> normalized media time.
    // `anchor` is the current media-time anchor (video DTS/PTS elapsed). The
    // *ForLog params only feed the diagnostic log line and have no effect on
    // the result.
    int64_t ResolveOffset(int64_t ttmlBegin, int64_t sourceBegin, int64_t anchor,
                          int64_t currentPtsForLog, int64_t currentDtsForLog,
                          int64_t segmentStartForLog, int64_t segmentTimeOffsetForLog);

    // Atomically computes sourceBegin and resolves the offset under a single
    // lock acquisition so programStart changes cannot interleave between
    // SourceTime() and ResolveOffset().
    int64_t ResolveOffsetForTtml(int64_t ttmlBegin, int64_t anchor,
                                 int64_t currentPtsForLog, int64_t currentDtsForLog,
                                 int64_t segmentStartForLog, int64_t segmentTimeOffsetForLog,
                                 int64_t* outSourceBegin = nullptr);

private:
    static constexpr int64_t kResyncBackToleranceRt = 5 * 10000000LL; // 5s, 100ns units

    int64_t ResolveOffsetLocked(int64_t ttmlBegin, int64_t sourceBegin, int64_t anchor,
                                int64_t currentPtsForLog, int64_t currentDtsForLog,
                                int64_t segmentStartForLog, int64_t segmentTimeOffsetForLog);

    mutable std::mutex m_mutex;
    int64_t m_programStartRt{-1};
    uint32_t m_programId{0};
    bool m_awaitProgramStart{false};
    int64_t m_ntpRt{-1};
    int64_t m_ntpMediaRt{-1};
    bool m_awaitNtp{false};
    int64_t m_timeOffset{0};
    int64_t m_lastTtmlBegin{-1};
    int64_t m_offsetProgramStartRt{-1};
    uint32_t m_offsetProgramId{0};
    bool m_offsetUsesNtp{false};
    // Whether m_timeOffset holds a calibrated value. A separate flag is
    // required because a legitimate offset can be negative (TTML begin <
    // media PTS), so a "< 0 means unset" sentinel would mis-fire on every cue.
    bool m_offsetValid{false};
};
