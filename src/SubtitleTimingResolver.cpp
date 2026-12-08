#include "SubtitleTimingResolver.h"
#include "DebugLog.h"

#define LogMsg MmtTlvLogInfo
#define LogDetail MmtTlvLogDebug

void SubtitleTimingResolver::Reset(bool awaitProgramStart)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_programStartRt = -1;
    m_programId = 0;
    m_awaitProgramStart = awaitProgramStart;
    m_ntpRt = -1;
    m_ntpMediaRt = -1;
    m_awaitNtp = false;
    m_timeOffset = 0;
    m_lastTtmlBegin = -1;
    m_offsetProgramStartRt = -1;
    m_offsetProgramId = 0;
    m_offsetUsesNtp = false;
    m_offsetValid = false;
}

int64_t SubtitleTimingResolver::OnProgramStart(int64_t programStartRt, uint32_t programId)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const int64_t oldStart = m_programStartRt;
    m_programId = programId;
    m_programStartRt = programStartRt;
    m_awaitProgramStart = false;
    return oldStart;
}

void SubtitleTimingResolver::OnNtpAnchor(int64_t ntpRt, int64_t ntpMediaRt)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_ntpRt = ntpRt;
    m_ntpMediaRt = ntpMediaRt;
    m_awaitNtp = false;
}

int64_t SubtitleTimingResolver::SourceTime(int64_t ttmlTime) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_programStartRt >= 0)
        return m_programStartRt + ttmlTime;
    return ttmlTime;
}

int64_t SubtitleTimingResolver::ResolveOffset(int64_t ttmlBegin, int64_t sourceBegin, int64_t anchor,
                                              int64_t currentPtsForLog, int64_t currentDtsForLog,
                                              int64_t segmentStartForLog, int64_t segmentTimeOffsetForLog)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return ResolveOffsetLocked(ttmlBegin, sourceBegin, anchor,
                               currentPtsForLog, currentDtsForLog,
                               segmentStartForLog, segmentTimeOffsetForLog);
}

int64_t SubtitleTimingResolver::ResolveOffsetForTtml(int64_t ttmlBegin, int64_t anchor,
                                                     int64_t currentPtsForLog, int64_t currentDtsForLog,
                                                     int64_t segmentStartForLog, int64_t segmentTimeOffsetForLog,
                                                     int64_t* outSourceBegin)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const int64_t sourceBegin = (m_programStartRt >= 0) ? (m_programStartRt + ttmlBegin) : ttmlBegin;
    if (outSourceBegin) *outSourceBegin = sourceBegin;
    return ResolveOffsetLocked(ttmlBegin, sourceBegin, anchor,
                               currentPtsForLog, currentDtsForLog,
                               segmentStartForLog, segmentTimeOffsetForLog);
}

int64_t SubtitleTimingResolver::ResolveOffsetLocked(int64_t ttmlBegin, int64_t sourceBegin, int64_t anchor,
                                                    int64_t currentPtsForLog, int64_t currentDtsForLog,
                                                    int64_t segmentStartForLog, int64_t segmentTimeOffsetForLog)
{
    const int64_t programStartRt = m_programStartRt;
    const uint32_t programId = m_programId;
    const int64_t ntpRt = m_ntpRt;
    const int64_t ntpMediaRt = m_ntpMediaRt;
    const bool canUseNtp = (programStartRt >= 0 && ntpRt >= 0 && ntpMediaRt >= 0);

    int64_t offset = m_timeOffset;
    bool valid = m_offsetValid;
    bool usesNtp = m_offsetUsesNtp;

    if (valid) {
        const int64_t candidate = sourceBegin - offset;
        const int64_t lastTtmlBegin = m_lastTtmlBegin;
        const int64_t calibratedProgramStart = m_offsetProgramStartRt;
        if (programStartRt >= 0 && calibratedProgramStart != programStartRt) {
            LogMsg(L"SUBTITLE timing resync: programStart changed old=%I64d ms, new=%I64d ms, candidateStart=%I64d ms, anchor=%I64d ms, ttmlBegin=%I64d ms\n",
                   calibratedProgramStart / 10000,
                   programStartRt / 10000,
                   candidate / 10000,
                   anchor / 10000,
                   ttmlBegin / 10000);
            valid = false;
        } else if (programStartRt >= 0 && m_offsetProgramId != programId) {
            LogMsg(L"SUBTITLE timing resync: program changed old=0x%08X, new=0x%08X, programStart=%I64d ms, candidateStart=%I64d ms, anchor=%I64d ms, ttmlBegin=%I64d ms\n",
                   m_offsetProgramId,
                   programId,
                   programStartRt / 10000,
                   candidate / 10000,
                   anchor / 10000,
                   ttmlBegin / 10000);
            valid = false;
        }
        if (canUseNtp && !usesNtp) {
            LogMsg(L"SUBTITLE timing resync: switching to NTP anchor oldOffset=%I64d ms, ntp=%I64d ms, ntpMedia=%I64d ms, ttmlBegin=%I64d ms\n",
                   offset / 10000,
                   ntpRt / 10000,
                   ntpMediaRt / 10000,
                   ttmlBegin / 10000);
            valid = false;
        }
        if (lastTtmlBegin >= 0 && ttmlBegin + kResyncBackToleranceRt < lastTtmlBegin) {
            LogMsg(L"SUBTITLE timing resync: oldOffset=%I64d ms, candidateStart=%I64d ms, anchor=%I64d ms, current=%I64d ms, programStart=%I64d ms, lastTtmlBegin=%I64d ms, ttmlBegin=%I64d ms\n",
                   offset / 10000,
                   candidate / 10000,
                   anchor / 10000,
                   currentPtsForLog / 10000,
                   programStartRt / 10000,
                   lastTtmlBegin / 10000,
                   ttmlBegin / 10000);
            valid = false;
        }
    }

    if (!valid) {
        const int64_t baseAnchor = canUseNtp ? ntpMediaRt : anchor;
        offset = canUseNtp ? (ntpRt - ntpMediaRt) : (sourceBegin - anchor);
        m_timeOffset = offset;
        m_offsetProgramStartRt = programStartRt;
        m_offsetProgramId = programId;
        m_offsetUsesNtp = canUseNtp;
        m_offsetValid = true;
        LogMsg(L"SUBTITLE timing base set: sourceOffset=%I64d ms, anchor=%I64d ms, current=%I64d ms, currentDts=%I64d ms, segmentStart=%I64d ms, rapOffset=%I64d ms, programStart=%I64d ms, ntp=%I64d ms, ntpMedia=%I64d ms, useNtp=%d, ttmlBegin=%I64d ms, sourceBegin=%I64d ms\n",
               offset / 10000,
               baseAnchor / 10000,
               currentPtsForLog / 10000,
               currentDtsForLog / 10000,
               segmentStartForLog / 10000,
               segmentTimeOffsetForLog / 10000,
               programStartRt / 10000,
               ntpRt / 10000,
               ntpMediaRt / 10000,
               canUseNtp ? 1 : 0,
               ttmlBegin / 10000,
               sourceBegin / 10000);
    }

    m_lastTtmlBegin = ttmlBegin;
    return offset;
}
