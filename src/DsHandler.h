#pragma once
#include <functional>
#include <vector>
#include <mutex>
#include <map>
#include <set>
#include <cstdint>
#include <string>
#include "demuxerHandler.h"
#include "adtsConverter.h"
#include "additionalAribSubtitleInfo.h"

namespace MmtTlv { class MmtStream; struct MfuData; class MhEit; class NTPv4; class MmtTlvDemuxer; }

// Bridges dantto4k demuxer callbacks to DirectShow sample delivery.
// Uses long long (= REFERENCE_TIME = 100ns units) to avoid windows.h dependency here.
class CFilterDemuxerHandler : public MmtTlv::DemuxerHandler {
public:
    struct AudioStreamInfo {
        int streamIndex{-1};
        uint16_t packetId{0};
        int componentTag{-1};
        uint32_t samplingRate{0};
        uint16_t channels{2};
        bool latm{false};
        std::vector<uint8_t> extraData;
    };

    struct VideoStreamInfo {
        int streamIndex{-1};
        uint16_t packetId{0};
        int componentTag{-1};
        int width{0};
        int height{0};
        bool hasData{false};
        uint32_t frameRateNumerator{0};
        uint32_t frameRateDenominator{1};
        uint32_t aspectX{0};
        uint32_t aspectY{0};
    };

    struct SubtitleStreamInfo {
        int streamIndex{-1};
        uint16_t packetId{0};
        int componentTag{-1};
        bool hasData{false};
        std::optional<MmtTlv::AdditionalAribSubtitleInfo> control;
    };

    using SubtitleDocumentCallback = std::function<void(
        const SubtitleStreamInfo&, long long pts, long long dts,
        const uint8_t* data, size_t size)>;
    using SubtitleControlCallback = std::function<void(const std::vector<SubtitleStreamInfo>&)>;
    using VideoSelectionCallback = std::function<void(const std::optional<VideoStreamInfo>&)>;

    using SampleCallback = std::function<void(
        int streamIndex,
        bool keyframe,
        long long pts,   // DirectShow REFERENCE_TIME (100ns units), -1 = unknown
        long long dts,
        bool isFirstFragment,
        bool isLastFragment,
        const uint8_t* data,
        size_t size)>;

    // Subtitle TTML samples carry the component tag of the asset they came
    // from: the stream index is renumbered on every MPT, so it does not
    // identify the track on its own.
    using SubtitleCallback = std::function<void(
        int streamIndex,
        uint16_t packetId,
        int componentTag,
        long long pts,
        long long dts,
        const uint8_t* data,
        size_t size)>;

    using SubtitleResourceCallback = std::function<void(
        int streamIndex,
        int dataType,
        int subsampleNumber,
        int lastSubsampleNumber,
        long long pts,
        long long dts,
        const uint8_t* data,
        size_t size)>;

    // programId identifies the present event: (service_id << 16) | event_id.
    // Two programs can share a start time (a recording switched channels
    // between programs that both began on the hour), so the start time alone
    // does not tell that the program changed.
    using ProgramStartCallback = std::function<void(long long programStartRt, uint32_t programId)>;
    using NtpCallback = std::function<void(long long ntpRt)>;

    void setVideoCallback(SampleCallback cb) { m_videoCallback = std::move(cb); }
    void setVideoSelectionCallback(VideoSelectionCallback cb) { m_videoSelectionCallback = std::move(cb); }
    void setAudioCallback(SampleCallback cb) { m_audioCallback = std::move(cb); }
    void setSubtitleCallback(SubtitleCallback cb) { m_subtitleCallback = std::move(cb); }
    void setSubtitleDocumentCallback(SubtitleDocumentCallback cb) { m_subtitleDocumentCallback = std::move(cb); }
    void setSubtitleControlCallback(SubtitleControlCallback cb) { m_subtitleControlCallback = std::move(cb); }
    void setSubtitleResourceCallback(SubtitleResourceCallback cb) { m_subtitleResourceCallback = std::move(cb); }
    void setProgramStartCallback(ProgramStartCallback cb) { m_programStartCallback = std::move(cb); }
    void setNtpCallback(NtpCallback cb) { m_ntpCallback = std::move(cb); }

    void onVideoData(const MmtTlv::MmtStream& stream, const MmtTlv::MfuData& mfu) override;
    void onAudioData(const MmtTlv::MmtStream& stream, const MmtTlv::MfuData& mfu) override;
    void onSubtitleData(const MmtTlv::MmtStream& stream, const MmtTlv::MfuData& mfu) override;
    void onMhEit(const MmtTlv::MhEit& mhEit) override;
    void onNtp(const MmtTlv::NTPv4& ntp) override;
    void onMpt(const MmtTlv::Mpt& mpt) override;
    void onPlt(const MmtTlv::Plt& plt) override;
    void setDemuxer(MmtTlv::MmtTlvDemuxer& demuxer) { m_demuxer = &demuxer; }
    // Pre-scan and playback must use the same package, including after a seek.
    void copyServiceSelectionFrom(const CFilterDemuxerHandler& source);


    void reset()
    {
        m_basePts = -1;
        m_programStartTimeSec = -1;
        m_programId = 0;
        m_hasProgramId = false;
        m_audioArrivalPts.clear(); // a seek is not an arrival gap
        m_audioUpstreamDrops.clear();
        m_adtsConverters.clear();
        // Keep the selected service across seek/reset; Load clears it separately.
    }
    void resetAudioSelection();
    // One audio stream by its index, for pushing a format change to its pin.
    std::optional<AudioStreamInfo> getAudioStream(int streamIndex) const;
    std::vector<VideoStreamInfo> getVideoStreams() const;
    int getSelectedVideoStreamIndex() const;
    std::optional<VideoStreamInfo> getSelectedVideoStream() const;
    bool isSelectedVideoStream(size_t listIndex) const;
    bool selectVideoStreamByListIndex(size_t listIndex);
    bool selectVideoStreamByStreamIndex(int streamIndex);
    std::vector<AudioStreamInfo> getAudioStreams() const;
    // Language label of an audio asset, from any MPT seen since Load: the
    // MH-Audio component descriptor's text (UTF-8, e.g. "日本語"), or its
    // ISO 639 code when the broadcaster sent no text. Empty when unknown.
    std::string getAudioLanguage(uint16_t packetId, int componentTag) const;
    // Records a label found outside this handler's own demux, e.g. by a
    // targeted read at a sidecar map's MPT change. A text never gives way to
    // a bare code.
    void rememberAudioLanguage(uint16_t packetId, int componentTag,
                               const std::string& text, const std::string& code);
    std::vector<SubtitleStreamInfo> getSubtitleStreams() const;
    // Component tag of the subtitle asset sitting at this stream index in the
    // MPT that is currently in force, or -1 when it is not known.
    int getSubtitleComponentTag(int streamIndex) const;
    size_t getSubtitleStreamCount() const;
    // Whether the subtitle list (the MPT in force) still holds this asset.
    bool hasSubtitlePacket(uint16_t packetId) const;
    void setKnownVideoStreams(const std::vector<VideoStreamInfo>& streams);
    void setKnownAudioStreams(const std::vector<AudioStreamInfo>& streams);
    void setKnownSubtitleStreams(const std::vector<SubtitleStreamInfo>& streams);
    std::vector<AudioStreamInfo> getAdtsConvertibleAudioStreams() const;
    std::vector<AudioStreamInfo> getPlayableAudioStreams() const;
    void setRequireAdtsConvertibleAudio(bool require);
    void setAudioStreamListLocked(bool locked);
    int getSelectedAudioStreamIndex() const;
    bool isSelectedAudioStream(size_t listIndex) const;
    bool selectAudioStreamByListIndex(size_t listIndex);
    bool selectAudioStreamByStreamIndex(int streamIndex);

private:
    // Not const: it counts what it drops. A packet the selected service does
    // not list used to disappear silently, which is indistinguishable from a
    // gap the demuxer handed us.
    bool acceptsPacket(uint16_t packetId);
    // The PTS last handed to us per audio packet, before this filter does
    // anything with the frame. A gap here is upstream; a gap only at delivery
    // is ours.
    std::map<uint16_t, long long> m_audioArrivalPts;
    std::map<uint16_t, long long> m_rejectedPackets;
    // The demuxer's per-stream drop counters as of the last AU we saw, so the
    // next arrival reports how many it threw away in between and why.
    std::map<uint16_t, unsigned long long> m_audioUpstreamDrops;
    long long toRefTime(int64_t pts, const MmtTlv::MmtStream& stream);
    void rememberVideoStream(const MmtTlv::MmtStream& stream);
    bool shouldProcessVideoStream(uint16_t packetId) const;
    // Callers must hold m_videoMutex.
    void selectDefaultVideoStreamLocked();
    // Callers must hold m_videoMutex.
    void ensureVideoSelectionLocked();
    void rememberAudioStream(const MmtTlv::MmtStream& stream);
    int audioStreamIndexFor(const MmtTlv::MmtStream& stream) const;
    void rememberLatmConfig(int streamIndex, const uint8_t* data, size_t size);
    void rememberAdtsConvertibleAudioStream(int streamIndex);
    void rememberSubtitleStream(const MmtTlv::MmtStream& stream);
    bool shouldProcessAudioStream(int streamIndex) const;

    MmtTlv::MmtTlvDemuxer* m_demuxer{nullptr};
    std::optional<std::vector<uint8_t>> m_selectedPackage;
    std::optional<std::set<std::vector<uint8_t>>> m_availablePackages;
    std::map<std::vector<uint8_t>, std::set<uint16_t>> m_packagePackets;
    SampleCallback m_videoCallback;
    VideoSelectionCallback m_videoSelectionCallback;
    SampleCallback m_audioCallback;
    SubtitleCallback m_subtitleCallback;
    SubtitleDocumentCallback m_subtitleDocumentCallback;
    SubtitleControlCallback m_subtitleControlCallback;
    SubtitleResourceCallback m_subtitleResourceCallback;
    ProgramStartCallback m_programStartCallback;
    NtpCallback m_ntpCallback;
    std::map<uint16_t, ADTSConverter> m_adtsConverters;
    long long m_basePts{-1};  // first valid PTS seen, in 100ns units
    long long m_programStartTimeSec{-1};
    uint32_t m_programId{0};
    bool m_hasProgramId{false};
    // Service of the package the MPT describes (the last two bytes of the
    // MMT package id). A TLV stream can carry EIT p/f for several services;
    // only this one's present event is the program being played.
    uint16_t m_serviceId{0};
    bool m_hasServiceId{false};
    // A BS4K package can carry more than one hev1 asset (e.g. a 4K main video
    // plus a 1080p simulcast). They share one DirectShow video pin, so exactly
    // one of them may be delivered - mixing their MFU fragments produces
    // spliced, undecodable access units.
    mutable std::mutex m_videoMutex;
    std::vector<VideoStreamInfo> m_videoStreams;
    bool m_hasSelectedVideoStream{false};
    uint16_t m_selectedVideoPacketId{0};
    int m_selectedVideoComponentTag{-1};
    bool m_hasSelectedAudioStream{false};
    uint16_t m_selectedAudioPacketId{0};
    int m_selectedAudioComponentTag{-1};
    mutable std::mutex m_audioMutex;
    std::vector<AudioStreamInfo> m_audioStreams;
    struct AudioLanguage {
        std::string text;
        std::string code;
    };
    // Keyed by (packetId, componentTag). Guarded by m_audioMutex.
    std::map<std::pair<uint16_t, int>, AudioLanguage> m_audioLanguages;
    void rememberAudioLanguageLocked(uint16_t packetId, int componentTag,
                                     const std::string& text, const std::string& code);
    std::vector<int> m_adtsConvertibleAudioStreams;
    bool m_requireAdtsConvertibleAudio{false};
    bool m_audioStreamListLocked{false};
    mutable std::mutex m_subtitleMutex;
    std::vector<SubtitleStreamInfo> m_subtitleStreams;
};
