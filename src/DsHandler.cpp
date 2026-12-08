#include "DsHandler.h"
#include "DebugLog.h"
#include "SubtitleDocumentState.h"
#include "mmtStream.h"
#include "mpt.h"
#include "plt.h"
#include "mmtTlvDemuxer.h"
#include "mhEit.h"
#include "ntp.h"
#include "mmtDescriptors.h"
#include "mhStreamIdentificationDescriptor.h"
#include "mhAudioComponentDescriptor.h"
#include "videoComponentDescriptor.h"
#include "mhDataComponentDescriptor.h"
#include "mpuProcessorBase.h"  // NOPTS_VALUE
#include "timeUtil.h"
#include <windows.h>
#include <strsafe.h>
#include <algorithm>
#include <cstring>
#include <climits>
#include <numeric>
#include <ctime>

#define LogMsg MmtTlvLogInfo
#define LogDetail MmtTlvLogDebug

static bool IsCaptionComponentTag(int componentTag)
{
    return componentTag >= 0x30 && componentTag <= 0x37;
}

static uint16_t AudioModeToChannels(uint8_t audioMode)
{
    switch (audioMode) {
    case 0b00001: return 1;   // single mono
    case 0b00010: return 2;   // dual mono
    case 0b00011: return 2;   // stereo
    case 0b00100: return 3;   // 2/1
    case 0b00101: return 3;   // 3ch
    case 0b00110: return 4;   // 2/2
    case 0b00111: return 4;   // 4ch
    case 0b01000: return 5;   // 5ch
    case 0b01001: return 6;   // 5.1ch
    case 0b01010: return 7;   // 3/3.1
    case 0b01011: return 7;   // 6.1ch
    case 0b01100:
    case 0b01101:
    case 0b01110:
    case 0b01111: return 8;   // 7.1ch variants
    case 0b10000: return 12;  // 10.2ch
    case 0b10001: return 24;  // 22.2ch
    default: return 2;
    }
}

// ARIB STD-B10 video_resolution / video_aspect_ratio, as carried by the MMT
// video component descriptor.
static void VideoResolutionSize(uint8_t videoResolution, uint8_t videoAspectRatio,
                                int* width, int* height)
{
    int h = 0;
    switch (videoResolution) {
    case 1: h = 180; break;
    case 2: h = 240; break;
    case 3: h = 480; break;
    case 4: h = 720; break;
    case 5: h = 1080; break;
    case 6: h = 2160; break;
    case 7: h = 4320; break;
    default: h = 0; break;
    }

    const bool wide = (videoAspectRatio == 2 || videoAspectRatio == 3);
    if (width)
        *width = static_cast<int>(h * (wide ? 16.0 / 9.0 : 4.0 / 3.0));
    if (height)
        *height = h;
}

static void ApplyVideoDescriptor(CFilterDemuxerHandler::VideoStreamInfo& info,
                                 const MmtTlv::VideoComponentDescriptor& descriptor)
{
    VideoResolutionSize(descriptor.videoResolution, descriptor.videoAspectRatio, &info.width, &info.height);
    // STD-B60 Table 7-50; preserve the rational rate (including /1.001).
    static constexpr uint32_t rates[][2] = {
        {0,1}, {15,1}, {24000,1001}, {24,1}, {25,1}, {30000,1001}, {30,1},
        {50,1}, {60000,1001}, {60,1}, {100,1}, {120000,1001}, {120,1}
    };
    if (descriptor.videoFrameRate < std::size(rates)) {
        info.frameRateNumerator = rates[descriptor.videoFrameRate][0];
        info.frameRateDenominator = rates[descriptor.videoFrameRate][1];
    }
    if (descriptor.videoAspectRatio == 1) { info.aspectX = 4; info.aspectY = 3; }
    else if (descriptor.videoAspectRatio == 2 || descriptor.videoAspectRatio == 3) {
        info.aspectX = 16; info.aspectY = 9;
    }
    // Unspecified/wider-than-16:9 needs the coded dimensions/SAR; do not
    // advertise an invented 4:3 width from this descriptor alone.
    else { info.width = 0; }
}

static bool SameVideoIdentity(const CFilterDemuxerHandler::VideoStreamInfo& a,
                              const CFilterDemuxerHandler::VideoStreamInfo& b)
{
    if (a.packetId != b.packetId)
        return false;
    if (a.componentTag >= 0 && b.componentTag >= 0)
        return a.componentTag == b.componentTag;
    return true;
}

static long long ScaleToRefTime(int64_t value, int64_t num, int64_t den)
{
    if (value < 0 || num <= 0 || den <= 0)
        return -1;
    const uint64_t g1 = std::gcd(static_cast<uint64_t>(num), static_cast<uint64_t>(den));
    uint64_t n = static_cast<uint64_t>(num) / g1;
    uint64_t d = static_cast<uint64_t>(den) / g1;
    const uint64_t v = static_cast<uint64_t>(value);
    const uint64_t q = v / d;
    const uint64_t r = v % d;
    if (q > static_cast<uint64_t>(LLONG_MAX) / n)
        return -1;
    const uint64_t hi = q * n;
    uint64_t lo = 0;
    if (r == 0) {
        lo = 0;
    } else if (r <= UINT64_MAX / n) {
        lo = (r * n) / d;
    } else {
        // Binary shift-and-add of (r * n) / d without 128-bit overflow.
        uint64_t accQ = 0;
        uint64_t accR = 0;
        uint64_t curR = r;
        uint64_t mult = n;
        while (mult > 0) {
            if (mult & 1ULL) {
                accR += curR;
                if (accR >= d) { accR -= d; ++accQ; }
            }
            mult >>= 1;
            if (mult > 0) {
                const uint64_t doubled = curR + curR;
                if (doubled >= d) {
                    curR = doubled - d;
                    accQ += mult;
                } else {
                    curR = doubled;
                }
            }
        }
        lo = accQ;
    }
    if (hi > static_cast<uint64_t>(LLONG_MAX) - lo)
        return -1;
    return static_cast<long long>(hi + lo);
}

static long long Pcr27ToRefTime(int64_t pcr27)
{
    return ScaleToRefTime(pcr27, 10000000LL, 27000000LL);
}

static uint16_t AudioDescriptorChannels(const MmtTlv::MhAudioComponentDescriptor& audio)
{
    return AudioModeToChannels(audio.getAudioMode());
}

// The demuxer's per-stream drop counters live in dantto4k, which this filter
// builds against as a pinned checkout. Read them only where they exist, so a
// pin that predates them still compiles; the reporting starts by itself once
// the pin moves past them.
struct UpstreamDrops {
    unsigned long long total{};
    unsigned long long noTimestamp{};
    unsigned long long auIndexRange{};
    unsigned long long badFrame{};
    unsigned long long fragment{};
    unsigned long long malformed{};
    bool available{false};
};

template <class Stream>
    requires requires(const Stream& s) { s.droppedTotal(); }
static UpstreamDrops ReadUpstreamDrops(const Stream& stream)
{
    return {stream.droppedTotal(), stream.droppedNoTimestamp, stream.droppedAuIndexRange,
            stream.droppedBadFrame, stream.droppedFragment, stream.droppedMalformed, true};
}

template <class Stream>
static UpstreamDrops ReadUpstreamDrops(const Stream&)
{
    return {};
}

static bool SameAudioIdentity(const CFilterDemuxerHandler::AudioStreamInfo& a,
                              const CFilterDemuxerHandler::AudioStreamInfo& b)
{
    if (a.packetId != b.packetId)
        return false;
    if (a.componentTag >= 0 && b.componentTag >= 0)
        return a.componentTag == b.componentTag;
    return true;
}

template<class Tracks>
static auto FindAudioTrack(Tracks& tracks, const CFilterDemuxerHandler::AudioStreamInfo& info)
{
    auto it = std::find_if(tracks.begin(), tracks.end(), [&](const auto& known) {
        return SameAudioIdentity(known, info);
    });
    if (it == tracks.end() && info.componentTag >= 0)
        it = std::find_if(tracks.begin(), tracks.end(), [&](const auto& known) {
            return known.componentTag == info.componentTag;
        });
    return it;
}

long long CFilterDemuxerHandler::toRefTime(int64_t pts, const MmtTlv::MmtStream& stream)
{
    if (pts == static_cast<int64_t>(MmtTlv::NOPTS_VALUE) || pts < 0) {
        return -1;
    }

    const auto& tb = stream.getTimeBase();
    if (tb.den <= 0 || tb.num <= 0) {
        // fallback: assume 90kHz
        return ScaleToRefTime(pts, 10000000LL, 90000LL);
    }

    const uint64_t g = std::gcd(static_cast<uint64_t>(10000000LL), static_cast<uint64_t>(tb.den));
    const uint64_t scaleNum = 10000000ULL / g;
    const uint64_t scaleDen = static_cast<uint64_t>(tb.den) / g;
    if (static_cast<uint64_t>(tb.num) > static_cast<uint64_t>(LLONG_MAX) / scaleNum) {
        return -1;
    }
    return ScaleToRefTime(pts, static_cast<int64_t>(static_cast<uint64_t>(tb.num) * scaleNum),
                          static_cast<int64_t>(scaleDen));
}

void CFilterDemuxerHandler::selectDefaultVideoStreamLocked()
{
    if (m_videoStreams.empty())
        return;

    // ARIB assigns component_tag 0 to the main video; a simulcast or secondary
    // view gets a higher tag. Prefer the lowest tag, falling back to MPT order
    // when no tag is known.
    auto best = m_videoStreams.begin();
    for (auto it = m_videoStreams.begin(); it != m_videoStreams.end(); ++it) {
        const int bestTag = best->componentTag < 0 ? 0x7FFFFFFF : best->componentTag;
        const int tag = it->componentTag < 0 ? 0x7FFFFFFF : it->componentTag;
        if (tag < bestTag)
            best = it;
    }

    if (m_hasSelectedVideoStream &&
        m_selectedVideoPacketId == best->packetId &&
        m_selectedVideoComponentTag == best->componentTag) {
        return;
    }

    m_selectedVideoPacketId = best->packetId;
    m_selectedVideoComponentTag = best->componentTag;
    m_hasSelectedVideoStream = true;
    LogMsg(L"MMT/TLV Video selected packetId=0x%04X componentTag=%d streamIndex=%d %dx%d\n",
           best->packetId, best->componentTag, best->streamIndex, best->width, best->height);
}

void CFilterDemuxerHandler::ensureVideoSelectionLocked()
{
    if (m_videoStreams.empty()) {
        m_hasSelectedVideoStream = false;
        m_selectedVideoPacketId = 0;
        m_selectedVideoComponentTag = -1;
        return;
    }

    if (!m_hasSelectedVideoStream) {
        selectDefaultVideoStreamLocked();
        return;
    }

    // A packetId identifies one asset, so the selection is still valid as long
    // as an asset with that packetId is present.
    auto selected = std::find_if(m_videoStreams.begin(), m_videoStreams.end(),
        [this](const VideoStreamInfo& info) {
            return info.packetId == m_selectedVideoPacketId;
        });
    if (selected != m_videoStreams.end()) {
        // The packet itself can be reused for a different component. Keep
        // selection metadata current so the producer sees that identity change.
        m_selectedVideoComponentTag = selected->componentTag;
        return;
    }

    // The selected asset is gone from the MPT. A recording that spans a channel
    // change does exactly this: every asset of the new channel gets a new
    // packetId. Holding on to the old one would drop the video for the rest of
    // the file while the audio pins keep playing, since audio is not filtered
    // by packetId.
    // Prefer an asset carrying the same component tag so an explicit pick is
    // honoured across the change, and fall back to the default choice.
    const unsigned previousPacketId = m_selectedVideoPacketId;
    const int previousTag = m_selectedVideoComponentTag;
    if (previousTag >= 0) {
        auto sameTag = std::find_if(m_videoStreams.begin(), m_videoStreams.end(),
            [previousTag](const VideoStreamInfo& info) {
                return info.componentTag == previousTag;
            });
        if (sameTag != m_videoStreams.end()) {
            m_selectedVideoPacketId = sameTag->packetId;
            m_selectedVideoComponentTag = sameTag->componentTag;
            LogMsg(L"MMT/TLV Video selection followed the MPT: packetId=0x%04X -> 0x%04X componentTag=%d streamIndex=%d\n",
                   previousPacketId, sameTag->packetId, sameTag->componentTag, sameTag->streamIndex);
            return;
        }
    }

    m_hasSelectedVideoStream = false;
    selectDefaultVideoStreamLocked();
    LogMsg(L"MMT/TLV Video selection reset after the MPT dropped packetId=0x%04X\n",
           previousPacketId);
}

void CFilterDemuxerHandler::rememberVideoStream(const MmtTlv::MmtStream& stream)
{
    std::lock_guard<std::mutex> lock(m_videoMutex);

    VideoStreamInfo info;
    info.streamIndex = static_cast<int>(stream.getStreamIndex());
    info.packetId = stream.getPacketId();
    info.componentTag = stream.getComponentTag();
    info.hasData = true;
    if (auto desc = stream.getVideoComponentDescriptor()) {
        ApplyVideoDescriptor(info, desc->get());
    }

    auto it = std::find_if(m_videoStreams.begin(), m_videoStreams.end(),
        [&info](const VideoStreamInfo& known) {
            return SameVideoIdentity(known, info);
        });
    if (it != m_videoStreams.end()) {
        it->streamIndex = info.streamIndex;
        it->hasData = true;
        if (info.frameRateNumerator > 0) {
            it->frameRateNumerator = info.frameRateNumerator;
            it->frameRateDenominator = info.frameRateDenominator;
        }
        if (info.aspectX > 0) { it->aspectX = info.aspectX; it->aspectY = info.aspectY; }
        if (info.width > 0 && info.height > 0) {
            it->width = info.width;
            it->height = info.height;
        }
        return;
    }

    m_videoStreams.push_back(info);
    LogDetail(L"MMT/TLV Video discovered streamIndex=%d, packetId=0x%04X, componentTag=%d, %dx%d\n",
              info.streamIndex, info.packetId, info.componentTag, info.width, info.height);
    ensureVideoSelectionLocked();
}

bool CFilterDemuxerHandler::shouldProcessVideoStream(uint16_t packetId) const
{
    std::lock_guard<std::mutex> lock(m_videoMutex);
    if (!m_hasSelectedVideoStream)
        return true;

    // Compare the packetId the data actually came from. Looking the stream up by
    // its stream index first would mix up two identities: the index is assigned
    // per asset position and is reused by the next channel's assets, so after a
    // channel change it resolves to the wrong entry.
    return packetId == m_selectedVideoPacketId;
}

std::optional<CFilterDemuxerHandler::AudioStreamInfo>
CFilterDemuxerHandler::getAudioStream(int streamIndex) const
{
    std::lock_guard<std::mutex> lock(m_audioMutex);
    const auto it = std::find_if(m_audioStreams.begin(), m_audioStreams.end(),
        [streamIndex](const AudioStreamInfo& info) { return info.streamIndex == streamIndex; });
    return it == m_audioStreams.end() ? std::nullopt : std::optional<AudioStreamInfo>(*it);
}

std::vector<CFilterDemuxerHandler::VideoStreamInfo> CFilterDemuxerHandler::getVideoStreams() const
{
    std::lock_guard<std::mutex> lock(m_videoMutex);
    return m_videoStreams;
}

int CFilterDemuxerHandler::getSelectedVideoStreamIndex() const
{
    std::lock_guard<std::mutex> lock(m_videoMutex);
    if (!m_hasSelectedVideoStream)
        return -1;
    for (const auto& info : m_videoStreams) {
        if (info.packetId == m_selectedVideoPacketId &&
            (info.componentTag < 0 || m_selectedVideoComponentTag < 0 ||
             info.componentTag == m_selectedVideoComponentTag)) {
            return info.streamIndex;
        }
    }
    return -1;
}

std::optional<CFilterDemuxerHandler::VideoStreamInfo> CFilterDemuxerHandler::getSelectedVideoStream() const
{
    std::lock_guard<std::mutex> lock(m_videoMutex);
    if (!m_hasSelectedVideoStream) return std::nullopt;
    const auto it = std::find_if(m_videoStreams.begin(), m_videoStreams.end(), [this](const auto& stream) {
        return stream.packetId == m_selectedVideoPacketId;
    });
    return it == m_videoStreams.end() ? std::nullopt : std::optional<VideoStreamInfo>(*it);
}

bool CFilterDemuxerHandler::isSelectedVideoStream(size_t listIndex) const
{
    std::lock_guard<std::mutex> lock(m_videoMutex);
    if (!m_hasSelectedVideoStream || listIndex >= m_videoStreams.size())
        return false;
    const auto& info = m_videoStreams[listIndex];
    if (info.packetId != m_selectedVideoPacketId)
        return false;
    if (info.componentTag >= 0 && m_selectedVideoComponentTag >= 0)
        return info.componentTag == m_selectedVideoComponentTag;
    return true;
}

bool CFilterDemuxerHandler::selectVideoStreamByListIndex(size_t listIndex)
{
    std::lock_guard<std::mutex> lock(m_videoMutex);
    if (listIndex >= m_videoStreams.size())
        return false;

    const auto& info = m_videoStreams[listIndex];
    m_selectedVideoPacketId = info.packetId;
    m_selectedVideoComponentTag = info.componentTag;
    m_hasSelectedVideoStream = true;
    LogMsg(L"MMT/TLV Video selection changed: listIndex=%zu packetId=0x%04X componentTag=%d streamIndex=%d\n",
           listIndex, info.packetId, info.componentTag, info.streamIndex);
    return true;
}

bool CFilterDemuxerHandler::selectVideoStreamByStreamIndex(int streamIndex)
{
    std::lock_guard<std::mutex> lock(m_videoMutex);
    auto it = std::find_if(m_videoStreams.begin(), m_videoStreams.end(),
        [streamIndex](const VideoStreamInfo& info) {
            return info.streamIndex == streamIndex;
        });
    if (it == m_videoStreams.end())
        return false;

    m_selectedVideoPacketId = it->packetId;
    m_selectedVideoComponentTag = it->componentTag;
    m_hasSelectedVideoStream = true;
    return true;
}

int CFilterDemuxerHandler::audioStreamIndexFor(const MmtTlv::MmtStream& stream) const
{
    // Audio pins, LATM decoders and the selection are keyed by the stream index
    // the asset had when the audio list was built. The demuxer renumbers assets
    // on every MPT, so an asset can arrive under another index later on (or
    // under an index another asset's pin owns). Report the known entry's index,
    // found by asset identity, so the data keeps going to its own pin. An
    // unknown asset with a known component tag is the same logical track from
    // another channel's package (the recording spans a channel change), so it
    // continues on that track's pin.
    const int streamIndex = static_cast<int>(stream.getStreamIndex());
    AudioStreamInfo info;
    info.packetId = stream.getPacketId();
    info.componentTag = stream.getComponentTag();

    std::lock_guard<std::mutex> lock(m_audioMutex);
    auto it = FindAudioTrack(m_audioStreams, info);
    // A core index can be recycled after an asset disappears. Once pins are
    // fixed, it is not an identity and must never select an unrelated pin.
    if (it == m_audioStreams.end() && m_audioStreamListLocked) {
        static volatile LONG s_audioUnknownTrackLogs = 0;
        if (InterlockedIncrement(&s_audioUnknownTrackLogs) <= 8) {
            LogMsg(L"MMT/TLV Audio dropped, no logical pin owns this track: packetId=0x%04X componentTag=%d streamIndex=%d\n",
                   info.packetId, info.componentTag, streamIndex);
        }
        return -1;
    }
    if (it == m_audioStreams.end() || it->streamIndex < 0 || it->streamIndex == streamIndex)
        return streamIndex;

    static volatile LONG s_audioIndexRemapLogs = 0;
    if (InterlockedIncrement(&s_audioIndexRemapLogs) <= 8) {
        LogMsg(L"MMT/TLV Audio stream index remapped: packetId=0x%04X componentTag=%d streamIndex=%d -> %d\n",
               info.packetId, info.componentTag, streamIndex, it->streamIndex);
    }
    return it->streamIndex;
}

void CFilterDemuxerHandler::rememberAudioStream(const MmtTlv::MmtStream& stream)
{
    std::lock_guard<std::mutex> lock(m_audioMutex);
    if (m_audioStreamListLocked)
        return;

    int streamIndex = static_cast<int>(stream.getStreamIndex());
    if (m_requireAdtsConvertibleAudio &&
        !stream.is22_2chAudio() &&
        std::find(m_adtsConvertibleAudioStreams.begin(),
                  m_adtsConvertibleAudioStreams.end(),
                  streamIndex) == m_adtsConvertibleAudioStreams.end()) {
        return;
    }

    AudioStreamInfo info;
    info.streamIndex = streamIndex;
    info.packetId = stream.getPacketId();
    info.componentTag = stream.getComponentTag();
    info.samplingRate = stream.getSamplingRate();
    if (auto desc = stream.getMhAudioComponentDescriptor())
        info.channels = AudioDescriptorChannels(desc->get());
    else
        info.channels = stream.is22_2chAudio() ? 24 : 2;
    info.latm = stream.is22_2chAudio();

    auto it = std::find_if(m_audioStreams.begin(), m_audioStreams.end(),
        [&info](const AudioStreamInfo& known) {
            return SameAudioIdentity(known, info);
        });
    if (it != m_audioStreams.end()) {
        it->streamIndex = info.streamIndex;
        it->samplingRate = info.samplingRate;
        it->channels = info.channels;
        it->latm = info.latm;
        if (it->latm && it->extraData.empty())
            LogDetail(L"MMT/TLV Audio LATM stream known without extra data: streamIndex=%d\n", streamIndex);
        return;
    }

    m_audioStreams.push_back(info);
    LogDetail(L"MMT/TLV Audio discovered streamIndex=%d, packetId=0x%04X, componentTag=%d, samplingRate=%u, format=%s, channels=%u\n",
           info.streamIndex, info.packetId, info.componentTag, info.samplingRate,
           info.latm ? L"LATM" : L"ADTS", info.channels);
}

void CFilterDemuxerHandler::rememberLatmConfig(int streamIndex, const uint8_t* data, size_t size)
{
    if (!data || size < 9)
        return;

    const uint16_t syncWord = static_cast<uint16_t>((data[0] << 3) | ((data[1] & 0xE0) >> 5));
    if (syncWord != 0x2B7)
        return;
    // ISO/IEC 14496-3 AudioMuxElement: MSB of byte 3 is useSameStreamMux (1 = no StreamMuxConfig).
    if ((data[3] & 0x80) != 0)
        return;

    std::lock_guard<std::mutex> lock(m_audioMutex);
    auto it = std::find_if(m_audioStreams.begin(), m_audioStreams.end(),
        [streamIndex](const AudioStreamInfo& info) {
            return info.streamIndex == streamIndex;
        });
    if (it == m_audioStreams.end() || !it->latm || !it->extraData.empty())
        return;

    constexpr size_t kStreamMuxConfigProbeBytes = 6;
    it->extraData.assign(data + 3, data + 3 + kStreamMuxConfigProbeBytes);

    WCHAR hex[64]{};
    WCHAR* cursor = hex;
    size_t remaining = ARRAYSIZE(hex);
    for (uint8_t b : it->extraData) {
        HRESULT hr = StringCchPrintfW(cursor, remaining, L"%02X ", b);
        if (FAILED(hr))
            break;
        size_t used = wcslen(cursor);
        cursor += used;
        remaining -= used;
    }
    LogDetail(L"MMT/TLV Audio LATM extra data captured: streamIndex=%d, bytes=%zu, data=%s\n",
              streamIndex, it->extraData.size(), hex);
}

bool CFilterDemuxerHandler::shouldProcessAudioStream(int streamIndex) const
{
    if (streamIndex < 0) return false;
    std::lock_guard<std::mutex> lock(m_audioMutex);
    if (!m_requireAdtsConvertibleAudio)
        return true;

    // Each DirectShow audio output pin represents one stream.  MPC-BE may switch
    // between those pins without calling IAMStreamSelect::Enable, so demux-time
    // filtering by the selected stream identity can starve the selected pin.
    auto known = std::find_if(m_audioStreams.begin(), m_audioStreams.end(),
        [streamIndex](const AudioStreamInfo& info) {
            return info.streamIndex == streamIndex;
        });
    if (known != m_audioStreams.end())
        return true;

    return std::find(m_adtsConvertibleAudioStreams.begin(),
                     m_adtsConvertibleAudioStreams.end(),
                     streamIndex) != m_adtsConvertibleAudioStreams.end();
}

void CFilterDemuxerHandler::rememberAdtsConvertibleAudioStream(int streamIndex)
{
    std::lock_guard<std::mutex> lock(m_audioMutex);
    if (std::find(m_adtsConvertibleAudioStreams.begin(),
                  m_adtsConvertibleAudioStreams.end(),
                  streamIndex) == m_adtsConvertibleAudioStreams.end()) {
        m_adtsConvertibleAudioStreams.push_back(streamIndex);
        LogDetail(L"MMT/TLV Audio ADTS conversion available: streamIndex=%d\n", streamIndex);
    }
}

void CFilterDemuxerHandler::rememberSubtitleStream(const MmtTlv::MmtStream& stream)
{
    std::lock_guard<std::mutex> lock(m_subtitleMutex);
    int streamIndex = static_cast<int>(stream.getStreamIndex());
    const uint16_t packetId = stream.getPacketId();
    const int componentTag = stream.getComponentTag();

    // The stream index is an asset position, and an MPT change can hand it to
    // another asset (a commentary audio asset appearing shifts every later
    // index by one). Entries are therefore matched on the packetId, and any
    // other entry still holding this index is stale: it must not answer
    // getSubtitleComponentTag() for this stream.
    auto releaseIndex = [this, streamIndex, packetId]() {
        for (auto& known : m_subtitleStreams) {
            if (known.streamIndex == streamIndex && known.packetId != packetId) {
                LogDetail(L"MMT/TLV Subtitle stale stream index released: streamIndex=%d packetId=0x%04X componentTag=%d\n",
                          known.streamIndex, known.packetId, known.componentTag);
                known.streamIndex = -1;
            }
        }
    };

    auto it = std::find_if(m_subtitleStreams.begin(), m_subtitleStreams.end(),
        [packetId](const SubtitleStreamInfo& info) {
            return info.packetId == packetId;
        });
    if (it != m_subtitleStreams.end()) {
        if (it->streamIndex != streamIndex ||
            (componentTag >= 0 && it->componentTag != componentTag)) {
            LogMsg(L"MMT/TLV Subtitle stream moved: packetId=0x%04X streamIndex=%d -> %d componentTag=%d -> %d\n",
                   packetId, it->streamIndex, streamIndex, it->componentTag,
                   componentTag >= 0 ? componentTag : it->componentTag);
            it->streamIndex = streamIndex;
            if (componentTag >= 0)
                it->componentTag = componentTag;
            releaseIndex();
        }
        if (!it->hasData) {
            it->hasData = true;
            LogDetail(L"MMT/TLV Subtitle data seen streamIndex=%d, packetId=0x%04X, componentTag=%d\n",
                   it->streamIndex, it->packetId, it->componentTag);
        }
        return;
    }

    SubtitleStreamInfo info;
    info.streamIndex = streamIndex;
    info.packetId = packetId;
    info.componentTag = componentTag;
    info.hasData = true;

    if (IsCaptionComponentTag(info.componentTag)) {
        const int companionTag = info.componentTag + 8;
        auto companion = std::find_if(m_subtitleStreams.begin(), m_subtitleStreams.end(),
            [companionTag](const SubtitleStreamInfo& known) {
                return !known.hasData && known.componentTag == companionTag;
            });
        if (companion != m_subtitleStreams.end()) {
            LogMsg(L"MMT/TLV Subtitle replacing management stream: oldStreamIndex=%d oldPacketId=0x%04X oldComponentTag=%d -> streamIndex=%d packetId=0x%04X componentTag=%d\n",
                   companion->streamIndex,
                   companion->packetId,
                   companion->componentTag,
                   info.streamIndex,
                   info.packetId,
                   info.componentTag);
            *companion = info;
            releaseIndex();
            return;
        }
    }

    releaseIndex();
    m_subtitleStreams.push_back(info);
    LogDetail(L"MMT/TLV Subtitle discovered streamIndex=%d, packetId=0x%04X, componentTag=%d, data=1\n",
           info.streamIndex, info.packetId, info.componentTag);
}

bool CFilterDemuxerHandler::acceptsPacket(uint16_t packetId)
{
    if (!m_selectedPackage)
        return !m_availablePackages; // Legacy/test callbacks before any SI.
    const auto it = m_packagePackets.find(*m_selectedPackage);
    if (it != m_packagePackets.end() && it->second.contains(packetId))
        return true;

    const long long dropped = ++m_rejectedPackets[packetId];
    if (dropped <= 5 || (dropped % 500) == 0) {
        LogMsg(L"MMT/TLV packet 0x%04X is not in the selected service: dropped #%I64d\n",
               packetId, dropped);
    }
    return false;
}

void CFilterDemuxerHandler::copyServiceSelectionFrom(const CFilterDemuxerHandler& source)
{
    m_selectedPackage = source.m_selectedPackage;
    m_availablePackages = source.m_availablePackages;
    m_packagePackets = source.m_packagePackets;
    m_serviceId = source.m_serviceId;
    m_hasServiceId = source.m_hasServiceId;
}

void CFilterDemuxerHandler::onPlt(const MmtTlv::Plt& plt)
{
    std::set<std::vector<uint8_t>> available;
    std::optional<std::vector<uint8_t>> first;
    for (const auto& entry : plt.entries) {
        if (entry.locationInfos.locationType != 0 || entry.mmtPackageIdByte.size() < 2)
            continue;
        available.insert(entry.mmtPackageIdByte);
        if (!first) first = entry.mmtPackageIdByte;
    }
    m_availablePackages = std::move(available);
    std::erase_if(m_packagePackets, [&](const auto& entry) {
        return !m_availablePackages->contains(entry.first);
    });
    if (m_selectedPackage && m_availablePackages->contains(*m_selectedPackage))
        return;
    if (m_selectedPackage == first)
        return;
    m_selectedPackage = first;
    m_hasServiceId = first.has_value();
    if (first) {
        m_serviceId = static_cast<uint16_t>(((*first)[first->size() - 2] << 8) | first->back());
    }
    m_hasProgramId = false;
    m_adtsConverters.clear();
    m_programStartTimeSec = -1;
    // Keep the video/subtitle lists and the video selection: the next MPT
    // compares against them to detect the asset change and announce the new
    // dimensions through the selection callback.
    if (m_videoSelectionCallback) m_videoSelectionCallback(std::nullopt);
    // A confirmed service change invalidates resources waiting for the old one.
    if (m_subtitleControlCallback) m_subtitleControlCallback({});
}

void CFilterDemuxerHandler::onMpt(const MmtTlv::Mpt& mpt)
{
    if (mpt.mmtPackageIdByte.size() < 2 ||
        (m_availablePackages && !m_availablePackages->contains(mpt.mmtPackageIdByte)))
        return;
    auto& packets = m_packagePackets[mpt.mmtPackageIdByte];
    packets.clear();
    for (const auto& asset : mpt.assets)
        for (const auto& location : asset.locationInfos)
            if (location.locationType == 0) packets.insert(location.packetId);
    if (!m_selectedPackage) m_selectedPackage = mpt.mmtPackageIdByte;
    if (*m_selectedPackage != mpt.mmtPackageIdByte)
        return; // Another simultaneously multiplexed service is not a channel change.

    if (mpt.mmtPackageIdByte.size() >= 2) {
        const uint16_t serviceId = static_cast<uint16_t>(
            (mpt.mmtPackageIdByte[mpt.mmtPackageIdByte.size() - 2] << 8) | mpt.mmtPackageIdByte.back());
        if (!m_hasServiceId || serviceId != m_serviceId) {
            LogMsg(L"MMT/TLV MPT service: serviceId=0x%04X%s\n", serviceId,
                   m_hasServiceId ? L" (changed)" : L"");
            m_serviceId = serviceId;
            m_hasServiceId = true;
        }
    }

    std::vector<VideoStreamInfo> discoveredVideos;
    std::vector<AudioStreamInfo> discovered;
    struct DiscoveredLanguage {
        uint16_t packetId;
        int componentTag;
        std::string text;
        std::string code;
    };
    std::vector<DiscoveredLanguage> discoveredLanguages;
    std::vector<SubtitleStreamInfo> discoveredSubtitles;
    int streamIndex = 0;

    for (const auto& asset : mpt.assets) {
        bool hasPacketLocation = false;
        uint16_t packetId = 0;
        for (const auto& locationInfo : asset.locationInfos) {
            if (locationInfo.locationType == 0) {
                hasPacketLocation = true;
                packetId = locationInfo.packetId;
                break;
            }
        }
        if (!hasPacketLocation)
            continue;

        const bool isSupportedStream =
            asset.assetType == MmtTlv::AssetType::hev1 ||
            asset.assetType == MmtTlv::AssetType::mp4a ||
            asset.assetType == MmtTlv::AssetType::stpp ||
            asset.assetType == MmtTlv::AssetType::aapp;

        if (!isSupportedStream)
            continue;

        const auto* registered = m_demuxer ? m_demuxer->getStream(packetId) : nullptr;
        const int assetIndex = registered ? static_cast<int>(registered->getStreamIndex()) : streamIndex;
        if (asset.assetType == MmtTlv::AssetType::hev1) {
            VideoStreamInfo info;
            info.streamIndex = assetIndex;
            info.packetId = packetId;

            for (const auto& descriptor : asset.descriptors.list) {
                switch (descriptor->getDescriptorTag()) {
                case MmtTlv::MhStreamIdentificationDescriptor::kDescriptorTag:
                {
                    const auto* streamId = static_cast<const MmtTlv::MhStreamIdentificationDescriptor*>(descriptor.get());
                    info.componentTag = streamId->componentTag;
                    break;
                }
                case MmtTlv::VideoComponentDescriptor::kDescriptorTag:
                {
                    const auto* video = static_cast<const MmtTlv::VideoComponentDescriptor*>(descriptor.get());
                    info.componentTag = video->componentTag;
                    ApplyVideoDescriptor(info, *video);
                    break;
                }
                }
            }

            discoveredVideos.push_back(info);
        } else if (asset.assetType == MmtTlv::AssetType::mp4a) {
            AudioStreamInfo info;
            info.streamIndex = assetIndex;
            info.packetId = packetId;
            std::string languageText;
            std::string languageCode;

            for (const auto& descriptor : asset.descriptors.list) {
                switch (descriptor->getDescriptorTag()) {
                case MmtTlv::MhStreamIdentificationDescriptor::kDescriptorTag:
                {
                    const auto* streamId = static_cast<const MmtTlv::MhStreamIdentificationDescriptor*>(descriptor.get());
                    info.componentTag = streamId->componentTag;
                    break;
                }
                case MmtTlv::MhAudioComponentDescriptor::kDescriptorTag:
                {
                    const auto* audio = static_cast<const MmtTlv::MhAudioComponentDescriptor*>(descriptor.get());
                    info.componentTag = audio->componentTag;
                    info.samplingRate = audio->getConvertedSamplingRate();
                    info.channels = AudioDescriptorChannels(*audio);
                    info.latm = audio->is22_2chAudio();
                    languageText = audio->text;
                    languageCode.assign(audio->language1, strnlen(audio->language1, 3));
                    break;
                }
                }
            }

            if (!languageText.empty() || !languageCode.empty())
                discoveredLanguages.push_back({info.packetId, info.componentTag, languageText, languageCode});
            discovered.push_back(info);
        } else if (asset.assetType == MmtTlv::AssetType::stpp) {
            SubtitleStreamInfo info;
            info.streamIndex = assetIndex;
            info.packetId = packetId;

            for (const auto& descriptor : asset.descriptors.list) {
                if (descriptor->getDescriptorTag() == MmtTlv::MhStreamIdentificationDescriptor::kDescriptorTag) {
                    const auto* streamId = static_cast<const MmtTlv::MhStreamIdentificationDescriptor*>(descriptor.get());
                    info.componentTag = streamId->componentTag;
                } else if (descriptor->getDescriptorTag() == MmtTlv::MhDataComponentDescriptor::kDescriptorTag) {
                    const auto* data = static_cast<const MmtTlv::MhDataComponentDescriptor*>(descriptor.get());
                    MmtTlv::AdditionalAribSubtitleInfo control;
                    MmtTlv::Common::ReadStream bytes(data->additionalDataComponentInfo);
                    if (data->dataComponentId == 0x0020 && control.unpack(bytes))
                        info.control = control;
                }
            }

            discoveredSubtitles.push_back(info);
        }

        ++streamIndex;
    }

    bool videoSelectionChanged = false;
    {
        std::lock_guard<std::mutex> lock(m_videoMutex);
        const bool hadSelection = m_hasSelectedVideoStream;
        const uint16_t oldPacketId = m_selectedVideoPacketId;
        const int oldTag = m_selectedVideoComponentTag;
        const auto oldVideo = std::find_if(m_videoStreams.begin(), m_videoStreams.end(),
            [&](const auto& video) { return video.packetId == oldPacketId; });
        const int oldWidth = oldVideo == m_videoStreams.end() ? 0 : oldVideo->width;
        const int oldHeight = oldVideo == m_videoStreams.end() ? 0 : oldVideo->height;
        for (auto& info : discoveredVideos) {
            auto it = std::find_if(m_videoStreams.begin(), m_videoStreams.end(),
                [&info](const VideoStreamInfo& known) {
                    return SameVideoIdentity(known, info);
                });
            if (it != m_videoStreams.end()) {
                // The demuxer counts a stream index per packet location while
                // this walk counts one per asset, so once data has been seen the
                // index observed there is the authoritative one.
                info.streamIndex = it->streamIndex;
                info.hasData = it->hasData;
            }
        }

        bool changed = discoveredVideos.size() != m_videoStreams.size();
        if (!changed) {
            for (size_t i = 0; i < discoveredVideos.size(); ++i) {
                if (discoveredVideos[i].streamIndex != m_videoStreams[i].streamIndex ||
                    discoveredVideos[i].packetId != m_videoStreams[i].packetId ||
                    discoveredVideos[i].componentTag != m_videoStreams[i].componentTag ||
                    discoveredVideos[i].width != m_videoStreams[i].width ||
                    discoveredVideos[i].height != m_videoStreams[i].height ||
                    discoveredVideos[i].frameRateNumerator != m_videoStreams[i].frameRateNumerator ||
                    discoveredVideos[i].frameRateDenominator != m_videoStreams[i].frameRateDenominator ||
                    discoveredVideos[i].aspectX != m_videoStreams[i].aspectX ||
                    discoveredVideos[i].aspectY != m_videoStreams[i].aspectY) {
                    changed = true;
                    break;
                }
            }
        }

        if (changed) {
            m_videoStreams = discoveredVideos;
            LogMsg(L"MMT/TLV Video MPT updated: assets=%u, videoStreams=%zu\n",
                   static_cast<unsigned>(mpt.assets.size()), m_videoStreams.size());
            for (size_t i = 0; i < m_videoStreams.size(); ++i) {
                const auto& info = m_videoStreams[i];
                LogDetail(L"MMT/TLV Video MPT stream[%zu]: streamIndex=%d, packetId=0x%04X, componentTag=%d, %dx%d, data=%d\n",
                          i, info.streamIndex, info.packetId, info.componentTag,
                          info.width, info.height, info.hasData ? 1 : 0);
            }
        }

        // An explicit selection survives MPT updates, but only while the asset
        // it points at is still there.
        ensureVideoSelectionLocked();
        videoSelectionChanged = hadSelection && (m_videoStreams.empty() ||
            oldPacketId != m_selectedVideoPacketId || oldTag != m_selectedVideoComponentTag);
        const auto selected = std::find_if(m_videoStreams.begin(), m_videoStreams.end(),
            [&](const auto& video) { return video.packetId == m_selectedVideoPacketId; });
        if (hadSelection && selected != m_videoStreams.end() &&
            (selected->width != oldWidth || selected->height != oldHeight))
            videoSelectionChanged = true;
    }
    // The callback may query the selected stream; never call it under the lock.
    if (videoSelectionChanged && m_videoSelectionCallback)
        m_videoSelectionCallback(getSelectedVideoStream());

    // Update subtitles before audio: the audio block returns early once the
    // audio list is locked after pin creation, and an MPT change that shifts
    // the stream indices (e.g. a commentary audio asset appearing) must still
    // reach the subtitle list, or captions get resolved to the wrong track.
    {
        std::lock_guard<std::mutex> lock(m_subtitleMutex);
        for (auto& info : discoveredSubtitles) {
            // Match on the packetId, which identifies one asset. The stream
            // index is assigned per asset position and the next channel's
            // assets reuse it, so matching on it would carry the flag over to a
            // different asset once a recording spans a channel change.
            auto it = std::find_if(m_subtitleStreams.begin(), m_subtitleStreams.end(),
                [&info](const SubtitleStreamInfo& known) {
                    return known.packetId == info.packetId;
                });
            if (it != m_subtitleStreams.end())
                info.hasData = it->hasData;
        }

        bool changed = discoveredSubtitles.size() != m_subtitleStreams.size();
        if (!changed) {
            for (size_t i = 0; i < discoveredSubtitles.size(); ++i) {
                if (discoveredSubtitles[i].streamIndex != m_subtitleStreams[i].streamIndex ||
                    discoveredSubtitles[i].packetId != m_subtitleStreams[i].packetId ||
                    discoveredSubtitles[i].componentTag != m_subtitleStreams[i].componentTag ||
                    discoveredSubtitles[i].hasData != m_subtitleStreams[i].hasData ||
                    !DsSubtitle::SameControl(discoveredSubtitles[i].control, m_subtitleStreams[i].control)) {
                    changed = true;
                    break;
                }
            }
        }

        if (changed) {
            m_subtitleStreams = discoveredSubtitles;
            LogMsg(L"MMT/TLV Subtitle MPT updated: assets=%u, subtitleStreams=%zu\n",
                   static_cast<unsigned>(mpt.assets.size()), m_subtitleStreams.size());
            for (size_t i = 0; i < m_subtitleStreams.size(); ++i) {
                const auto& info = m_subtitleStreams[i];
                LogDetail(L"MMT/TLV Subtitle MPT stream[%zu]: streamIndex=%d, packetId=0x%04X, componentTag=%d, data=%d\n",
                       i, info.streamIndex, info.packetId, info.componentTag, info.hasData ? 1 : 0);
            }
        }
    }

    if (m_subtitleControlCallback)
        m_subtitleControlCallback(discoveredSubtitles);

    if (!discovered.empty()) {
        std::lock_guard<std::mutex> lock(m_audioMutex);
        // Languages are kept even after the stream list is locked: a track
        // that first appears mid-recording still gets its label.
        for (const auto& language : discoveredLanguages)
            rememberAudioLanguageLocked(language.packetId, language.componentTag,
                                        language.text, language.code);
        for (auto& info : discovered) {
            auto it = FindAudioTrack(m_audioStreams, info);
            if (it != m_audioStreams.end()) {
                info.streamIndex = it->streamIndex;
                if (it->packetId == info.packetId && it->latm == info.latm &&
                    it->samplingRate == info.samplingRate && it->channels == info.channels)
                    info.extraData = it->extraData;
            } else if (m_audioStreamListLocked) {
                info.streamIndex = -1;
            }
        }

        if (m_requireAdtsConvertibleAudio || m_audioStreamListLocked) {
            discovered.erase(std::remove_if(discovered.begin(), discovered.end(),
                [this](const AudioStreamInfo& info) {
                    if (info.streamIndex < 0) return true;
                    if (!m_requireAdtsConvertibleAudio) return false;
                    if (info.latm)
                        return false;
                    return std::find(m_adtsConvertibleAudioStreams.begin(),
                                     m_adtsConvertibleAudioStreams.end(),
                                     info.streamIndex) == m_adtsConvertibleAudioStreams.end();
                }),
                discovered.end());
        }
        if (discovered.empty())
            return;

        if (m_audioStreamListLocked) {
            // The set of streams is fixed once pins exist, but an asset can
            // change format in place: at an ARIB channel boundary the packet
            // that carried 22.2ch starts carrying 5.1ch and the 5.1ch one
            // stereo. That has to reach the pin, or it keeps announcing the
            // channel count the pre-scan saw.
            bool missing = false;
            for (const auto& info : discovered) {
                auto it = FindAudioTrack(m_audioStreams, info);
                if (it == m_audioStreams.end()) {
                    missing = true;
                    continue;
                }
                const bool formatChanged = it->packetId != info.packetId ||
                    it->samplingRate != info.samplingRate ||
                    it->channels != info.channels || it->latm != info.latm ||
                    it->extraData != info.extraData;
                if (!formatChanged)
                    continue;
                LogMsg(L"MMT/TLV Audio format changed in place: streamIndex=%d, packetId=0x%04X, %s %uch %uHz -> %s %uch %uHz\n",
                       it->streamIndex, it->packetId,
                       it->latm ? L"LATM" : L"ADTS", it->channels, it->samplingRate,
                       info.latm ? L"LATM" : L"ADTS", info.channels, info.samplingRate);
                if (m_hasSelectedAudioStream && m_selectedAudioPacketId == it->packetId) {
                    m_selectedAudioPacketId = info.packetId;
                    m_selectedAudioComponentTag = info.componentTag;
                }
                it->packetId = info.packetId;
                it->componentTag = info.componentTag;
                it->samplingRate = info.samplingRate;
                it->channels = info.channels;
                it->latm = info.latm;
                it->extraData = info.extraData;
            }
            if (missing) {
                LogDetail(L"MMT/TLV Audio MPT changed after pin creation; keeping PreScan audio list (%zu stream(s))\n",
                       m_audioStreams.size());
            }
            return;
        }

        bool changed = discovered.size() != m_audioStreams.size();
        if (!changed) {
            for (size_t i = 0; i < discovered.size(); ++i) {
                if (discovered[i].streamIndex != m_audioStreams[i].streamIndex ||
                    discovered[i].packetId != m_audioStreams[i].packetId ||
                    discovered[i].componentTag != m_audioStreams[i].componentTag ||
                    discovered[i].samplingRate != m_audioStreams[i].samplingRate ||
                    discovered[i].channels != m_audioStreams[i].channels ||
                    discovered[i].latm != m_audioStreams[i].latm ||
                    discovered[i].extraData != m_audioStreams[i].extraData) {
                    changed = true;
                    break;
                }
            }
        }

        if (changed) {
            m_audioStreams = discovered;
            if (!m_hasSelectedAudioStream && !m_audioStreams.empty()) {
                m_selectedAudioPacketId = m_audioStreams.front().packetId;
                m_selectedAudioComponentTag = m_audioStreams.front().componentTag;
                m_hasSelectedAudioStream = true;
            }

            LogMsg(L"MMT/TLV Audio MPT updated: assets=%u, audioStreams=%zu, selectedPacketId=0x%04X, selectedComponentTag=%d\n",
                   static_cast<unsigned>(mpt.assets.size()),
                   m_audioStreams.size(),
                   m_hasSelectedAudioStream ? m_selectedAudioPacketId : 0,
                   m_hasSelectedAudioStream ? m_selectedAudioComponentTag : -1);
            for (size_t i = 0; i < m_audioStreams.size(); ++i) {
                const auto& info = m_audioStreams[i];
                LogDetail(L"MMT/TLV Audio MPT stream[%zu]: streamIndex=%d, packetId=0x%04X, componentTag=%d, samplingRate=%u, format=%s, channels=%u, extra=%zu\n",
                       i, info.streamIndex, info.packetId, info.componentTag, info.samplingRate,
                       info.latm ? L"LATM" : L"ADTS", info.channels, info.extraData.size());
            }
        }
    }
}

std::vector<CFilterDemuxerHandler::AudioStreamInfo> CFilterDemuxerHandler::getAudioStreams() const
{
    std::lock_guard<std::mutex> lock(m_audioMutex);
    return m_audioStreams;
}

std::string CFilterDemuxerHandler::getAudioLanguage(uint16_t packetId, int componentTag) const
{
    std::lock_guard<std::mutex> lock(m_audioMutex);
    auto it = m_audioLanguages.find({packetId, componentTag});
    // A recording that spans a channel change carries the same logical track
    // under another packetId; the component tag still names it.
    if (it == m_audioLanguages.end() && componentTag >= 0) {
        it = std::find_if(m_audioLanguages.begin(), m_audioLanguages.end(),
            [componentTag](const auto& entry) { return entry.first.second == componentTag; });
    }
    if (it == m_audioLanguages.end())
        return {};
    return it->second.text.empty() ? it->second.code : it->second.text;
}

void CFilterDemuxerHandler::rememberAudioLanguage(uint16_t packetId, int componentTag,
                                                  const std::string& text, const std::string& code)
{
    std::lock_guard<std::mutex> lock(m_audioMutex);
    rememberAudioLanguageLocked(packetId, componentTag, text, code);
}

void CFilterDemuxerHandler::rememberAudioLanguageLocked(uint16_t packetId, int componentTag,
                                                        const std::string& text, const std::string& code)
{
    if (text.empty() && code.empty())
        return;
    auto& language = m_audioLanguages[{packetId, componentTag}];
    // The first MPT of a programme can carry the code without the text.
    if (!text.empty())
        language.text = text;
    if (!code.empty())
        language.code = code;
}

std::vector<CFilterDemuxerHandler::SubtitleStreamInfo> CFilterDemuxerHandler::getSubtitleStreams() const
{
    std::lock_guard<std::mutex> lock(m_subtitleMutex);
    return m_subtitleStreams;
}

int CFilterDemuxerHandler::getSubtitleComponentTag(int streamIndex) const
{
    std::lock_guard<std::mutex> lock(m_subtitleMutex);
    auto it = std::find_if(m_subtitleStreams.begin(), m_subtitleStreams.end(),
        [streamIndex](const SubtitleStreamInfo& info) {
            return info.streamIndex == streamIndex;
        });
    return it != m_subtitleStreams.end() ? it->componentTag : -1;
}

size_t CFilterDemuxerHandler::getSubtitleStreamCount() const
{
    std::lock_guard<std::mutex> lock(m_subtitleMutex);
    return m_subtitleStreams.size();
}

bool CFilterDemuxerHandler::hasSubtitlePacket(uint16_t packetId) const
{
    std::lock_guard<std::mutex> lock(m_subtitleMutex);
    return std::any_of(m_subtitleStreams.begin(), m_subtitleStreams.end(),
        [packetId](const SubtitleStreamInfo& info) {
            return info.packetId == packetId;
        });
}

void CFilterDemuxerHandler::resetAudioSelection()
{
    m_selectedPackage.reset();
    m_availablePackages.reset();
    m_packagePackets.clear();
    m_adtsConverters.clear();
    m_rejectedPackets.clear();
    m_hasServiceId = false;
    m_serviceId = 0;
    {
        std::lock_guard<std::mutex> videoLock(m_videoMutex);
        m_videoStreams.clear();
        m_hasSelectedVideoStream = false;
        m_selectedVideoPacketId = 0;
        m_selectedVideoComponentTag = -1;
    }
    std::lock_guard<std::mutex> lock(m_audioMutex);
    m_hasSelectedAudioStream = false;
    m_selectedAudioPacketId = 0;
    m_selectedAudioComponentTag = -1;
    m_audioStreams.clear();
    m_audioLanguages.clear();
    m_adtsConvertibleAudioStreams.clear();
    m_requireAdtsConvertibleAudio = false;
    m_audioStreamListLocked = false;
    {
        std::lock_guard<std::mutex> subLock(m_subtitleMutex);
        m_subtitleStreams.clear();
    }
}

void CFilterDemuxerHandler::setKnownAudioStreams(const std::vector<AudioStreamInfo>& streams)
{
    std::lock_guard<std::mutex> lock(m_audioMutex);
    m_audioStreams = streams;
    if (!m_hasSelectedAudioStream && !m_audioStreams.empty()) {
        m_selectedAudioPacketId = m_audioStreams.front().packetId;
        m_selectedAudioComponentTag = m_audioStreams.front().componentTag;
        m_hasSelectedAudioStream = true;
        LogMsg(L"MMT/TLV Audio default packetId=0x%04X componentTag=%d streamIndex=%d\n",
               m_selectedAudioPacketId,
               m_selectedAudioComponentTag,
               m_audioStreams.front().streamIndex);
    }
}

void CFilterDemuxerHandler::setRequireAdtsConvertibleAudio(bool require)
{
    std::lock_guard<std::mutex> lock(m_audioMutex);
    m_requireAdtsConvertibleAudio = require;
    if (require) {
        for (const auto& info : m_audioStreams) {
            if (std::find(m_adtsConvertibleAudioStreams.begin(),
                          m_adtsConvertibleAudioStreams.end(),
                          info.streamIndex) == m_adtsConvertibleAudioStreams.end()) {
                m_adtsConvertibleAudioStreams.push_back(info.streamIndex);
            }
        }
    }
}

void CFilterDemuxerHandler::setAudioStreamListLocked(bool locked)
{
    std::lock_guard<std::mutex> lock(m_audioMutex);
    m_audioStreamListLocked = locked;
    LogMsg(L"MMT/TLV Audio stream list %s\n", locked ? L"locked" : L"unlocked");
}

std::vector<CFilterDemuxerHandler::AudioStreamInfo> CFilterDemuxerHandler::getAdtsConvertibleAudioStreams() const
{
    std::lock_guard<std::mutex> lock(m_audioMutex);
    std::vector<AudioStreamInfo> streams;
    for (const auto& info : m_audioStreams) {
        if (!info.latm &&
            std::find(m_adtsConvertibleAudioStreams.begin(),
                      m_adtsConvertibleAudioStreams.end(),
                      info.streamIndex) != m_adtsConvertibleAudioStreams.end()) {
            streams.push_back(info);
        }
    }
    return streams;
}

std::vector<CFilterDemuxerHandler::AudioStreamInfo> CFilterDemuxerHandler::getPlayableAudioStreams() const
{
    std::lock_guard<std::mutex> lock(m_audioMutex);
    std::vector<AudioStreamInfo> streams;

    for (const auto& info : m_audioStreams) {
        if (!info.latm &&
            std::find(m_adtsConvertibleAudioStreams.begin(),
                      m_adtsConvertibleAudioStreams.end(),
                      info.streamIndex) != m_adtsConvertibleAudioStreams.end()) {
            streams.push_back(info);
        }
    }

    for (const auto& info : m_audioStreams) {
        if (info.latm)
            streams.push_back(info);
    }

    return streams;
}

void CFilterDemuxerHandler::setKnownVideoStreams(const std::vector<VideoStreamInfo>& streams)
{
    std::lock_guard<std::mutex> lock(m_videoMutex);
    m_videoStreams = streams;
    ensureVideoSelectionLocked();
}

void CFilterDemuxerHandler::setKnownSubtitleStreams(const std::vector<SubtitleStreamInfo>& streams)
{
    std::lock_guard<std::mutex> lock(m_subtitleMutex);
    m_subtitleStreams = streams;
}

int CFilterDemuxerHandler::getSelectedAudioStreamIndex() const
{
    std::lock_guard<std::mutex> lock(m_audioMutex);
    if (!m_hasSelectedAudioStream)
        return -1;
    auto it = std::find_if(m_audioStreams.begin(), m_audioStreams.end(),
        [this](const AudioStreamInfo& info) {
            return info.packetId == m_selectedAudioPacketId &&
                   (m_selectedAudioComponentTag < 0 ||
                    info.componentTag < 0 ||
                    info.componentTag == m_selectedAudioComponentTag);
        });
    return it != m_audioStreams.end() ? it->streamIndex : -1;
}

bool CFilterDemuxerHandler::isSelectedAudioStream(size_t listIndex) const
{
    std::lock_guard<std::mutex> lock(m_audioMutex);
    if (!m_hasSelectedAudioStream || listIndex >= m_audioStreams.size())
        return false;

    const auto& info = m_audioStreams[listIndex];
    return info.packetId == m_selectedAudioPacketId &&
           (m_selectedAudioComponentTag < 0 ||
            info.componentTag < 0 ||
            info.componentTag == m_selectedAudioComponentTag);
}

bool CFilterDemuxerHandler::selectAudioStreamByListIndex(size_t listIndex)
{
    std::lock_guard<std::mutex> lock(m_audioMutex);
    if (listIndex >= m_audioStreams.size())
        return false;

    const auto& info = m_audioStreams[listIndex];
    m_selectedAudioPacketId = info.packetId;
    m_selectedAudioComponentTag = info.componentTag;
    m_hasSelectedAudioStream = true;
    LogMsg(L"MMT/TLV Audio selected by IAMStreamSelect: list=%zu, packetId=0x%04X, componentTag=%d, streamIndex=%d\n",
           listIndex, m_selectedAudioPacketId, m_selectedAudioComponentTag, info.streamIndex);
    return true;
}

bool CFilterDemuxerHandler::selectAudioStreamByStreamIndex(int streamIndex)
{
    std::lock_guard<std::mutex> lock(m_audioMutex);
    auto it = std::find_if(m_audioStreams.begin(), m_audioStreams.end(),
        [streamIndex](const AudioStreamInfo& info) {
            return info.streamIndex == streamIndex;
        });
    if (it == m_audioStreams.end())
        return false;

    m_selectedAudioPacketId = it->packetId;
    m_selectedAudioComponentTag = it->componentTag;
    m_hasSelectedAudioStream = true;
    LogMsg(L"MMT/TLV Audio selected by streamIndex=%d packetId=0x%04X componentTag=%d\n",
           streamIndex, m_selectedAudioPacketId, m_selectedAudioComponentTag);
    return true;
}

void CFilterDemuxerHandler::onVideoData(const MmtTlv::MmtStream& stream, const MmtTlv::MfuData& mfu)
{
    if (!acceptsPacket(stream.getPacketId())) return;

    if (!m_videoCallback || mfu.data.empty())
        return;

    rememberVideoStream(stream);

    // The video pin assembles one access unit at a time, so fragments from a
    // second hev1 asset would clear the accumulator mid-AU and splice their NAL
    // units into the primary stream. Deliver the selected stream only.
    if (!shouldProcessVideoStream(stream.getPacketId()))
        return;

    long long pts = toRefTime(static_cast<int64_t>(mfu.pts), stream);
    long long dts = toRefTime(static_cast<int64_t>(mfu.dts), stream);

    m_videoCallback(static_cast<int>(stream.getStreamIndex()),
                    mfu.keyframe, pts, dts, mfu.isFirstFragment, mfu.isLastFragment,
                    mfu.data.data(), mfu.data.size());
}

void CFilterDemuxerHandler::onAudioData(const MmtTlv::MmtStream& stream, const MmtTlv::MfuData& mfu)
{
    if (!acceptsPacket(stream.getPacketId())) return;

    // Probe the arrival side before anything else touches the frame: one AAC
    // frame is 21.3ms at 48kHz, so a step past 32ms means the demuxer handed us
    // a hole. Compare with the delivery gap the pin logs to tell the two apart.
    if (mfu.isLastFragment) {
        const long long arrival = toRefTime(static_cast<int64_t>(mfu.pts), stream);
        if (arrival >= 0) {
            auto& last = m_audioArrivalPts[stream.getPacketId()];
            if (last > 0 && arrival - last > 320000LL) {
                LogMsg(L"MMT/TLV Audio arrival gap: packetId=0x%04X, %I64d ms -> %I64d ms (step %I64d ms)\n",
                       stream.getPacketId(), last / 10000, arrival / 10000,
                       (arrival - last) / 10000);
            }
            if (arrival > last)
                last = arrival;
        }
    }

    // The demuxer drops an access unit whose MPU timestamp descriptor has not
    // caught up with a new MPU sequence, which is what a channel boundary
    // produces. It cannot report that itself - this frame is the first one
    // after the hole - so read its counters and name the reason here.
    if (const UpstreamDrops drops = ReadUpstreamDrops(stream); drops.available) {
        auto& seen = m_audioUpstreamDrops[stream.getPacketId()];
        if (drops.total > seen) {
            LogMsg(L"MMT/TLV Audio AUs dropped upstream: packetId=0x%04X, +%I64u (no timestamp=%I64u, au index=%I64u, bad frame=%I64u, fragment=%I64u, malformed=%I64u)\n",
                   stream.getPacketId(), drops.total - seen,
                   drops.noTimestamp, drops.auIndexRange, drops.badFrame,
                   drops.fragment, drops.malformed);
        }
        seen = drops.total;
    }

    if (!m_audioCallback || mfu.data.empty())
        return;

    rememberAudioStream(stream);
    const int streamIndex = audioStreamIndexFor(stream);
    if (streamIndex < 0) return;

    {
        std::lock_guard<std::mutex> lock(m_audioMutex);
        if (!m_hasSelectedAudioStream) {
            m_selectedAudioPacketId = stream.getPacketId();
            m_selectedAudioComponentTag = stream.getComponentTag();
            m_hasSelectedAudioStream = true;
            LogMsg(L"MMT/TLV Audio selected packetId=0x%04X componentTag=%d streamIndex=%d\n",
                   m_selectedAudioPacketId, m_selectedAudioComponentTag, streamIndex);
        }
    }

    if (!shouldProcessAudioStream(streamIndex))
        return;

    if (stream.is22_2chAudio()) {
        rememberLatmConfig(streamIndex, mfu.data.data(), mfu.data.size());

        long long pts = toRefTime(static_cast<int64_t>(mfu.pts), stream);
        long long dts = toRefTime(static_cast<int64_t>(mfu.dts), stream);

        m_audioCallback(streamIndex,
                        false, pts, dts, mfu.isFirstFragment, mfu.isLastFragment,
                        mfu.data.data(), mfu.data.size());
        return;
    }

    // Convert LOAS/LATM → ADTS for ordinary AAC streams.
    std::vector<uint8_t> adts;
    if (!m_adtsConverters[stream.getPacketId()].convert(mfu.data.data(), mfu.data.size(), adts) || adts.empty()) {
        static volatile LONG s_audioConvertFails = 0;
        LONG failNo = InterlockedIncrement(&s_audioConvertFails);
        if (failNo <= 20 || (failNo % 100) == 0) {
            WCHAR hex[64]{};
            WCHAR* cursor = hex;
            size_t remaining = ARRAYSIZE(hex);
            const size_t previewSize = (std::min)(mfu.data.size(), static_cast<size_t>(8));
            for (size_t i = 0; i < previewSize && remaining > 4; ++i) {
                HRESULT hr = StringCchPrintfW(cursor, remaining, L"%02X ", mfu.data[i]);
                if (FAILED(hr))
                    break;
                size_t used = wcslen(cursor);
                cursor += used;
                remaining -= used;
            }
            LogDetail(L"MMT/TLV Audio ADTS convert failed #%ld: streamIndex=%d, packetId=0x%04X, size=%zu, samplingRate=%u, firstBytes=%s\n",
                   failNo,
                   static_cast<int>(stream.getStreamIndex()),
                   stream.getPacketId(),
                   mfu.data.size(),
                   stream.getSamplingRate(),
                   hex);
        }
        return;
    }
    rememberAdtsConvertibleAudioStream(streamIndex);

    long long pts = toRefTime(static_cast<int64_t>(mfu.pts), stream);
    long long dts = toRefTime(static_cast<int64_t>(mfu.dts), stream);

    m_audioCallback(streamIndex,
                    false, pts, dts, mfu.isFirstFragment, mfu.isLastFragment,
                    adts.data(), adts.size());
}

void CFilterDemuxerHandler::onSubtitleData(const MmtTlv::MmtStream& stream, const MmtTlv::MfuData& mfu)
{
    if (!acceptsPacket(stream.getPacketId())) return;

    if (mfu.data.empty())
        return;

    rememberSubtitleStream(stream);

    long long pts = toRefTime(static_cast<int64_t>(mfu.pts), stream);
    long long dts = toRefTime(static_cast<int64_t>(mfu.dts), stream);

    static volatile LONG s_subtitleMfuLogCount = 0;
    LONG logNo = InterlockedIncrement(&s_subtitleMfuLogCount);
    if (logNo <= 120 || mfu.subtitleDataType != 0) {
        WCHAR hex[96] = {};
        WCHAR* cursor = hex;
        size_t remaining = ARRAYSIZE(hex);
        const size_t previewSize = (std::min)(mfu.data.size(), static_cast<size_t>(16));
        for (size_t i = 0; i < previewSize && remaining > 4; ++i) {
            HRESULT hr = StringCchPrintfW(cursor, remaining, L"%02X ", mfu.data[i]);
            if (FAILED(hr))
                break;
            size_t used = wcslen(cursor);
            cursor += used;
            remaining -= used;
        }
        WCHAR ptsText[32] = {};
        if (pts >= 0)
            StringCchPrintfW(ptsText, ARRAYSIZE(ptsText), L"%I64d ms", pts / 10000);
        else
            StringCchCopyW(ptsText, ARRAYSIZE(ptsText), L"none");
        LogMsg(L"MMT/TLV Subtitle MFU #%ld: streamIndex=%u packetId=0x%04X componentTag=%d type=%u subsample=%u/%u pts=%s size=%zu first=%s\n",
               logNo,
               stream.getStreamIndex(),
               stream.getPacketId(),
               stream.getComponentTag(),
               mfu.subtitleDataType,
               mfu.subtitleSubsampleNumber,
               mfu.subtitleLastSubsampleNumber,
               ptsText,
               mfu.data.size(),
               hex);
    }

    if (mfu.subtitleDataType != 0) {
        if (m_subtitleResourceCallback) {
            m_subtitleResourceCallback(static_cast<int>(stream.getStreamIndex()),
                                       mfu.subtitleDataType,
                                       mfu.subtitleSubsampleNumber,
                                       mfu.subtitleLastSubsampleNumber,
                                       pts, dts,
                                       mfu.data.data(), mfu.data.size());
        }
        return;
    }

    if (m_subtitleDocumentCallback) {
        SubtitleStreamInfo info;
        info.streamIndex = static_cast<int>(stream.getStreamIndex());
        info.packetId = stream.getPacketId();
        info.componentTag = stream.getComponentTag();
        info.hasData = true;
        info.control = stream.additionalAribSubtitleInfo();
        m_subtitleDocumentCallback(info, pts, dts, mfu.data.data(), mfu.data.size());
    }
    if (m_subtitleCallback)
        m_subtitleCallback(static_cast<int>(stream.getStreamIndex()),
                       stream.getPacketId(), stream.getComponentTag(), pts, dts,
                       mfu.data.data(), mfu.data.size());
}

void CFilterDemuxerHandler::onMhEit(const MmtTlv::MhEit& mhEit)
{
    // An authoritative empty PLT means no service is selected. Do not let
    // a stale event restart the program timeline while media is suppressed.
    if (m_availablePackages && !m_selectedPackage) return;

    if (!mhEit.isPf() || mhEit.sectionNumber != 0)
        return;

    // Until an MPT names the service, any present event is taken (as before);
    // the right service's EIT then corrects it, since a different service
    // means a different program id.
    if (m_hasServiceId && mhEit.serviceId != m_serviceId) {
        static volatile LONG s_otherServiceEitLogs = 0;
        if (InterlockedIncrement(&s_otherServiceEitLogs) <= 8) {
            LogDetail(L"MMT/TLV EIT ignored for another service: serviceId=0x%04X, playing=0x%04X\n",
                      mhEit.serviceId, m_serviceId);
        }
        return;
    }

    for (const auto& mhEvent : mhEit.events) {
        if (!mhEvent)
            continue;

        // EIT start_time carries JST wall-clock. std::mktime() would read it
        // in the host's local timezone, so use dantto4k's fixed +09:00
        // conversion instead - it also rejects unknown/out-of-range fields.
        uint64_t startSec{};
        if (!EITConvertStartTimeToUnixTime(mhEvent->startTime, &startSec))
            continue;

        const long long programStartSec = static_cast<long long>(startSec);
        const uint32_t programId =
            (static_cast<uint32_t>(mhEit.serviceId) << 16) | mhEvent->eventId;
        if (programStartSec == m_programStartTimeSec && m_hasProgramId && programId == m_programId)
            return;

        m_programStartTimeSec = programStartSec;
        m_programId = programId;
        m_hasProgramId = true;
        const long long programStartRt = programStartSec * 10000000LL;
        LogMsg(L"MMT/TLV EIT program start: unix=%I64d, rt=%I64d ms, serviceId=0x%04X, eventId=%u\n",
               programStartSec,
               programStartRt / 10000,
               mhEit.serviceId,
               mhEvent->eventId);
        if (m_programStartCallback)
            m_programStartCallback(programStartRt, programId);
        return;
    }
}

void CFilterDemuxerHandler::onNtp(const MmtTlv::NTPv4& ntp)
{
    if (!m_ntpCallback)
        return;

    const long long ntpRt = Pcr27ToRefTime(ntp.transmit_timestamp.toPcrValue());
    if (ntpRt < 0)
        return;

    m_ntpCallback(ntpRt);
}
