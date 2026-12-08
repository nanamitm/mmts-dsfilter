#pragma once
#include <streams.h>
#include <mutex>
#include <vector>
#include <cstdint>
#include <string>
#include <optional>

class CMmtTlvSplitter;
class COutputQueue;

// The video output pin also implements IMediaSeeking (forwarding to the filter)
// so that MPC-BE's graph manager can enable seeking without a COM identity
// violation.  The audio pin returns E_NOINTERFACE for IMediaSeeking.
enum class MmtTlvPinKind {
    Video,
    Audio,
    Subtitle,
};

class CMmtTlvOutputPin : public CBaseOutputPin, public IMediaSeeking, public IAMStreamSelect {
public:
    CMmtTlvOutputPin(bool isVideo, HRESULT* phr, CBaseFilter* pFilter,
                     CCritSec* pLock, LPCWSTR pName, int audioStreamIndex = -1);
    CMmtTlvOutputPin(MmtTlvPinKind kind, HRESULT* phr, CBaseFilter* pFilter,
                     CCritSec* pLock, LPCWSTR pName, int streamIndex = -1);
    ~CMmtTlvOutputPin();

    // IUnknown (exposes IMediaSeeking only on the video pin)
    DECLARE_IUNKNOWN
    STDMETHODIMP NonDelegatingQueryInterface(REFIID riid, void** ppv) override;

    // CBaseOutputPin
    HRESULT CheckMediaType(const CMediaType* pmt) override;
    HRESULT CompleteConnect(IPin* pReceivePin) override;
    HRESULT GetMediaType(int iPosition, CMediaType* pmt) override;
    HRESULT DecideBufferSize(IMemAllocator* pAlloc, ALLOCATOR_PROPERTIES* pprop) override;
    HRESULT Active() override;
    HRESULT Inactive() override;
    HRESULT DeliverBeginFlush() override;
    HRESULT DeliverEndFlush() override;
    HRESULT DeliverNewSegment(REFERENCE_TIME tStart, REFERENCE_TIME tStop, double dRate) override;

    // IQualityControl
    STDMETHODIMP Notify(IBaseFilter* pSender, Quality q) override;

    // False once the downstream has rejected enough samples in a row to call
    // this connection dead. The filter checks it before decoding anything for
    // this pin, so a pin nothing consumes costs no work on the demux thread.
    bool AcceptsSamples();

    // Deliver one ES fragment. Returns S_OK or an error.
    HRESULT DeliverSample(bool keyframe, REFERENCE_TIME pts, REFERENCE_TIME dts,
                          bool isFirstFragment, bool isLastFragment,
                          const uint8_t* data, size_t size, bool preroll = false);
    HRESULT DeliverTextSample(REFERENCE_TIME start, REFERENCE_TIME stop,
                              const char* text, size_t size);
    HRESULT DeliverEOS();

    // Called by the filter to set stream metadata before connection.
    void SetVideoInfo(int width, int height, uint32_t frameRateNumerator = 0,
                      uint32_t frameRateDenominator = 1, uint32_t aspectX = 0, uint32_t aspectY = 0);
    // Safe to call per access unit: both only record, and only a real change on
    // a connected pin schedules the media type for the next sample.
    void SetAudioInfo(int sampleRate, int channels, int bitdepth = 16, bool latm = false,
                      const std::vector<uint8_t>& extraData = {});
    void SetPcmAudioInfo(int sampleRate, int channels, int bitdepth = 16);
    void SetHevcExtradata(const std::vector<uint8_t>& extra) {
        std::lock_guard<std::mutex> lock(m_formatMutex);
        if (m_hevcExtradata == extra) return;
        m_hevcExtradata = extra;
        if (IsConnected()) m_videoFormatChanged = true;
    }
    // A logical audio pin can follow a new service's packet. Discard partial
    // data and mark the first sample, without discarding already queued audio.
    bool SetAudioSourcePacket(uint16_t packetId) {
        const bool changed = m_audioSourcePacket && *m_audioSourcePacket != packetId;
        m_audioSourcePacket = packetId;
        if (changed) ResetForSeek();
        return changed;
    }
    void SetTrackName(const std::wstring& name) { m_trackName = name; }
    void SetSubtitleComponentTag(int tag) { m_subtitleComponentTag = tag; }

    bool IsVideo() const { return m_kind == MmtTlvPinKind::Video; }
    bool IsAudio() const { return m_kind == MmtTlvPinKind::Audio; }
    bool IsSubtitle() const { return m_kind == MmtTlvPinKind::Subtitle; }
    int AudioStreamIndex() const { return m_audioStreamIndex; }
    int StreamIndex() const { return m_audioStreamIndex; }
    int SubtitleComponentTag() const { return m_subtitleComponentTag; }

    // Reset accumulation state after a seek (called by SeekTo)
    void ResetForSeek();
    void SetWaitForVideoRap(bool wait);

    // IMediaSeeking – all methods forward to the filter's implementation.
    // Only the video pin exposes this; audio pin returns E_NOINTERFACE.
    STDMETHODIMP GetCapabilities(DWORD* pCaps) override;
    STDMETHODIMP CheckCapabilities(DWORD* pCaps) override;
    STDMETHODIMP IsFormatSupported(const GUID* pFormat) override;
    STDMETHODIMP QueryPreferredFormat(GUID* pFormat) override;
    STDMETHODIMP GetTimeFormat(GUID* pFormat) override;
    STDMETHODIMP IsUsingTimeFormat(const GUID* pFormat) override;
    STDMETHODIMP SetTimeFormat(const GUID* pFormat) override;
    STDMETHODIMP GetDuration(LONGLONG* pDuration) override;
    STDMETHODIMP GetStopPosition(LONGLONG* pStop) override;
    STDMETHODIMP GetCurrentPosition(LONGLONG* pCurrent) override;
    STDMETHODIMP ConvertTimeFormat(LONGLONG* pTarget, const GUID* pTargetFormat,
                                   LONGLONG Source, const GUID* pSourceFormat) override;
    STDMETHODIMP SetPositions(LONGLONG* pCurrent, DWORD dwCurrentFlags,
                              LONGLONG* pStop, DWORD dwStopFlags) override;
    STDMETHODIMP GetPositions(LONGLONG* pCurrent, LONGLONG* pStop) override;
    STDMETHODIMP GetAvailable(LONGLONG* pEarliest, LONGLONG* pLatest) override;
    STDMETHODIMP SetRate(double dRate) override;
    STDMETHODIMP GetRate(double* pdRate) override;
    STDMETHODIMP GetPreroll(LONGLONG* pllPreroll) override;

    // IAMStreamSelect - forwards to the filter implementation.
    STDMETHODIMP Count(DWORD* pcStreams) override;
    STDMETHODIMP Info(long lIndex, AM_MEDIA_TYPE** ppmt, DWORD* pdwFlags,
                      LCID* plcid, DWORD* pdwGroup, LPWSTR* ppszName,
                      IUnknown** ppObject, IUnknown** ppUnk) override;
    STDMETHODIMP Enable(long lIndex, DWORD dwFlags) override;

private:
    static HRESULT OnReceiveResult(void* context, HRESULT result);
    CMmtTlvSplitter* Filter() const
        { return reinterpret_cast<CMmtTlvSplitter*>(m_pFilter); }

    MmtTlvPinKind m_kind{MmtTlvPinKind::Audio};
    bool m_isVideo;
    int m_audioStreamIndex{-1};
    // Subtitle pins are matched by component tag: the stream index is assigned
    // per asset position and the next channel's assets reuse it, so it stops
    // identifying a track once a recording spans a channel change.
    int m_subtitleComponentTag{-1};

    // Video
    int m_width{3840};
    int m_height{2160};
    REFERENCE_TIME m_videoFrameDuration{166667};
    uint32_t m_videoAspectX{16};
    uint32_t m_videoAspectY{9};
    bool m_videoFormatChanged{false};
    std::vector<uint8_t> m_hevcExtradata;

    // Audio
    int m_sampleRate{48000};
    int m_channels{2};
    int m_bitdepth{16};
    bool m_audioLatm{false};
    bool m_audioPcm{false};
    bool m_audioFormatChanged{false};
    std::optional<uint16_t> m_audioSourcePacket;
    std::vector<uint8_t> m_audioExtraData;
    std::wstring m_trackName;

    // Fragment accumulation buffer
    void ClearAccum() {
        m_accum.clear();
        m_accumPts = -1;
        m_accumDts = -1;
        m_accumKey = false;
        m_accumPreroll = false;
        m_accumActive = false;
    }

    mutable std::mutex m_formatMutex;

    std::vector<uint8_t> m_accum;
    bool m_accumActive{false};
    REFERENCE_TIME m_accumPts{-1};
    REFERENCE_TIME m_accumDts{-1};
    bool m_accumKey{false};
    bool m_accumPreroll{false};
    bool m_firstSample{true};
    bool m_logNextSample{false};
    bool m_waitForVideoRap{false};
    LONG m_droppedUntilRap{0};
    LONG m_droppedBeforeSegment{0};
    ULONGLONG m_videoFirstWallMs{0};
    REFERENCE_TIME m_videoFirstPts{-1};
    REFERENCE_TIME m_videoLastPts{-1};
    REFERENCE_TIME m_lastDeliveredPts{-1};
    LONG m_consecutiveDeliveryFailures{0};
    bool m_deliverySuppressed{false};

    COutputQueue* m_pQueue{nullptr};
};
