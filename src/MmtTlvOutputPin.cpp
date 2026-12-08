#include "MmtTlvOutputPin.h"
#include "DebugLog.h"
#include "MmtTlvSplitter.h"
#include "Guids.h"
#include <dvdmedia.h>   // VIDEOINFOHEADER2
#include <algorithm>
#include <atomic>
#include <numeric>

struct SUBTITLEINFO {
    DWORD dwOffset;
    CHAR IsoLang[4];
    WCHAR TrackName[256];
};

#define LogPinMsg MmtTlvLogInfo
#define LogPinDetail MmtTlvLogDebug

static constexpr REFERENCE_TIME kDiscontinuityGap = 2 * 10000000LL;

// MPC-BE leaves the audio pins it does not play connected and fails every
// Receive() on them. Producing for such a pin is pure loss: the 22.2ch LATM to
// PCM decode runs on the single demux thread that also feeds the video pin, so
// it eats the read-ahead the audio queue needs. Give up after this many
// consecutive failures and resume only on a flush/seek/new segment, which is
// where a track switch or a recovered connection shows up.
static constexpr LONG kMaxConsecutiveDeliveryFailures = 8;

// The audio side keeps its 64 frames, about 1.4s. Raising it to 256 was tried
// and measured over three five-minute runs: it changed nothing, because the
// allocator never ran dry at 64 either (every logged audio GetDeliveryBuffer
// wait was 0 ms) - the demux thread is clocked by the video allocator and
// cannot run ahead on its own. It is not free either: a downstream decoder that
// holds its filter lock across Deliver() then holds it for as long as the lead,
// which is how long a player's menu blocks when it queries that decoder.
// Right-sizing the video allocator below is what gave the demux thread its
// read-ahead.
// Measured over ten minutes of 8K 60p: access units average 96KB, 95% are under
// 260KB and the largest IRAP was 1.96MB. A 16MB buffer was therefore eight times
// the worst case, and it was the buffer size - not the committed bytes - that
// held the pipeline to 32 frames, barely half a second. 4MB keeps twice the
// observed headroom while the same 512MB holds 128 frames, about 2.1s, which is
// how far the demux thread can run ahead before the video allocator stops it.
static constexpr LONG kVideoBufferBytes = 4 * 1024 * 1024;
static constexpr LONG kVideoBuffers = 128;

static bool IsHevcRapNal(uint8_t nalType)
{
    // HEVC IRAP NAL units: BLA(16-18), IDR(19-20), CRA(21).
    return nalType >= 16 && nalType <= 21;
}

static const WCHAR* PinKindName(MmtTlvPinKind kind)
{
    switch (kind) {
    case MmtTlvPinKind::Video:
        return L"Video";
    case MmtTlvPinKind::Audio:
        return L"Audio";
    case MmtTlvPinKind::Subtitle:
        return L"Subtitle";
    default:
        return L"Unknown";
    }
}

static REFERENCE_TIME SubtractTimeOffset(REFERENCE_TIME rt, REFERENCE_TIME offset)
{
    if (rt < 0)
        return rt;
    rt -= offset;
    return rt < 0 ? 0 : rt;
}

CMmtTlvOutputPin::CMmtTlvOutputPin(bool isVideo, HRESULT* phr,
                                   CBaseFilter* pFilter, CCritSec* pLock, LPCWSTR pName,
                                   int audioStreamIndex)
    : CBaseOutputPin(NAME("MmtTlvOutputPin"), pFilter, pLock, phr, pName)
    , m_kind(isVideo ? MmtTlvPinKind::Video : MmtTlvPinKind::Audio)
    , m_isVideo(isVideo)
    , m_audioStreamIndex(audioStreamIndex)
{
}

CMmtTlvOutputPin::CMmtTlvOutputPin(MmtTlvPinKind kind, HRESULT* phr,
                                   CBaseFilter* pFilter, CCritSec* pLock, LPCWSTR pName,
                                   int streamIndex)
    : CBaseOutputPin(NAME("MmtTlvOutputPin"), pFilter, pLock, phr, pName)
    , m_kind(kind)
    , m_isVideo(kind == MmtTlvPinKind::Video)
    , m_audioStreamIndex(streamIndex)
{
}

CMmtTlvOutputPin::~CMmtTlvOutputPin()
{
    delete m_pQueue;
}

STDMETHODIMP CMmtTlvOutputPin::NonDelegatingQueryInterface(REFIID riid, void** ppv)
{
    // Expose IMediaSeeking on both video and audio pins (forwarding to filter)
    // so that the filter graph manager recognizes seeking is supported on all branches.
    if (riid == IID_IMediaSeeking)
        return GetInterface(static_cast<IMediaSeeking*>(this), ppv);
    if (riid == IID_IAMStreamSelect) {
        LogPinDetail(L"MMT/TLV %s pin QI for IAMStreamSelect\n", m_isVideo ? L"Video" : L"Audio");
        return GetInterface(static_cast<IAMStreamSelect*>(this), ppv);
    }
    return CBaseOutputPin::NonDelegatingQueryInterface(riid, ppv);
}

// ---------------------------------------------------------------------------
// IMediaSeeking – forward every call to the filter's implementation
// ---------------------------------------------------------------------------
#define FWD(call) return Filter()->call

STDMETHODIMP CMmtTlvOutputPin::GetCapabilities(DWORD* p)
    { FWD(GetCapabilities(p)); }
STDMETHODIMP CMmtTlvOutputPin::CheckCapabilities(DWORD* p)
    { FWD(CheckCapabilities(p)); }
STDMETHODIMP CMmtTlvOutputPin::IsFormatSupported(const GUID* p)
    { FWD(IsFormatSupported(p)); }
STDMETHODIMP CMmtTlvOutputPin::QueryPreferredFormat(GUID* p)
    { FWD(QueryPreferredFormat(p)); }
STDMETHODIMP CMmtTlvOutputPin::GetTimeFormat(GUID* p)
    { FWD(GetTimeFormat(p)); }
STDMETHODIMP CMmtTlvOutputPin::IsUsingTimeFormat(const GUID* p)
    { FWD(IsUsingTimeFormat(p)); }
STDMETHODIMP CMmtTlvOutputPin::SetTimeFormat(const GUID* p)
    { FWD(SetTimeFormat(p)); }
STDMETHODIMP CMmtTlvOutputPin::GetDuration(LONGLONG* p)
    { FWD(GetDuration(p)); }
STDMETHODIMP CMmtTlvOutputPin::GetStopPosition(LONGLONG* p)
    { FWD(GetStopPosition(p)); }
STDMETHODIMP CMmtTlvOutputPin::GetCurrentPosition(LONGLONG* p)
    { FWD(GetCurrentPosition(p)); }
STDMETHODIMP CMmtTlvOutputPin::ConvertTimeFormat(LONGLONG* pT, const GUID* pTF,
                                                  LONGLONG S, const GUID* pSF)
    { FWD(ConvertTimeFormat(pT, pTF, S, pSF)); }
STDMETHODIMP CMmtTlvOutputPin::SetPositions(LONGLONG* pC, DWORD fC,
                                             LONGLONG* pS, DWORD fS)
    { FWD(SetPositions(pC, fC, pS, fS)); }
STDMETHODIMP CMmtTlvOutputPin::GetPositions(LONGLONG* pC, LONGLONG* pS)
    { FWD(GetPositions(pC, pS)); }
STDMETHODIMP CMmtTlvOutputPin::GetAvailable(LONGLONG* pE, LONGLONG* pL)
    { FWD(GetAvailable(pE, pL)); }
STDMETHODIMP CMmtTlvOutputPin::SetRate(double d)
    { FWD(SetRate(d)); }
STDMETHODIMP CMmtTlvOutputPin::GetRate(double* p)
    { FWD(GetRate(p)); }
STDMETHODIMP CMmtTlvOutputPin::GetPreroll(LONGLONG* p)
    { FWD(GetPreroll(p)); }

STDMETHODIMP CMmtTlvOutputPin::Count(DWORD* pcStreams)
    { FWD(Count(pcStreams)); }
STDMETHODIMP CMmtTlvOutputPin::Info(long lIndex, AM_MEDIA_TYPE** ppmt, DWORD* pdwFlags,
                                    LCID* plcid, DWORD* pdwGroup, LPWSTR* ppszName,
                                    IUnknown** ppObject, IUnknown** ppUnk)
    { FWD(Info(lIndex, ppmt, pdwFlags, plcid, pdwGroup, ppszName, ppObject, ppUnk)); }
STDMETHODIMP CMmtTlvOutputPin::Enable(long lIndex, DWORD dwFlags)
    { FWD(Enable(lIndex, dwFlags)); }

#undef FWD

void CMmtTlvOutputPin::ResetForSeek()
{
    ClearAccum();
    m_firstSample = true;
    m_logNextSample = true;
    m_droppedBeforeSegment = 0;
    m_lastDeliveredPts = -1;
    m_consecutiveDeliveryFailures = 0;
    m_deliverySuppressed = false;
    if (m_isVideo) {
        m_waitForVideoRap = true;
        m_droppedUntilRap = 0;
        m_videoFirstWallMs = 0;
        m_videoFirstPts = -1;
        m_videoLastPts = -1;
    }
    LogPinDetail(L"MMT/TLV %s ResetForSeek\n", m_isVideo ? L"Video" : L"Audio");
}

void CMmtTlvOutputPin::SetWaitForVideoRap(bool wait)
{
    if (!m_isVideo)
        return;
    m_waitForVideoRap = wait;
    m_droppedUntilRap = 0;
    LogPinMsg(L"MMT/TLV Video wait for RAP %s\n", wait ? L"enabled" : L"disabled");
}

void CMmtTlvOutputPin::SetVideoInfo(int width, int height, uint32_t numerator,
                                   uint32_t denominator, uint32_t aspectX, uint32_t aspectY)
{
    std::lock_guard<std::mutex> lock(m_formatMutex);
    const int validWidth = width > 0 ? width : m_width;
    const int validHeight = height > 0 ? height : m_height;
    const REFERENCE_TIME duration = numerator && denominator
        ? (10000000LL * denominator + numerator / 2) / numerator : 166667;
    if (!aspectX || !aspectY) {
        if (validWidth > 0 && validHeight > 0) {
            const int divisor = std::gcd(validWidth, validHeight);
            aspectX = validWidth / divisor; aspectY = validHeight / divisor;
        } else { aspectX = 16; aspectY = 9; }
    }
    const bool changed = validWidth != m_width || validHeight != m_height || duration != m_videoFrameDuration ||
        aspectX != m_videoAspectX || aspectY != m_videoAspectY;
    m_width = validWidth; m_height = validHeight; m_videoFrameDuration = duration;
    m_videoAspectX = aspectX; m_videoAspectY = aspectY;
    // Notify an already connected decoder with the next complete sample.
    if (changed && IsConnected()) m_videoFormatChanged = true;
}

void CMmtTlvOutputPin::SetAudioInfo(int sampleRate, int channels, int bitdepth, bool latm,
                                   const std::vector<uint8_t>& extraData)
{
    std::lock_guard<std::mutex> lock(m_formatMutex);
    const bool changed = m_audioPcm || sampleRate != m_sampleRate || channels != m_channels ||
        bitdepth != m_bitdepth || latm != m_audioLatm || extraData != m_audioExtraData;
    m_sampleRate = sampleRate;
    m_channels = channels;
    m_bitdepth = bitdepth;
    m_audioLatm = latm;
    m_audioPcm = false;
    m_audioExtraData = extraData;
    // An ARIB channel boundary can hand the same asset a different format (the
    // packet carrying 22.2ch becomes 5.1ch, the 5.1ch one becomes stereo), so
    // an already connected decoder has to be told.
    if (changed && IsConnected()) m_audioFormatChanged = true;
}

void CMmtTlvOutputPin::SetPcmAudioInfo(int sampleRate, int channels, int bitdepth)
{
    std::lock_guard<std::mutex> lock(m_formatMutex);
    const bool changed = !m_audioPcm || sampleRate != m_sampleRate || channels != m_channels ||
        bitdepth != m_bitdepth;
    m_sampleRate = sampleRate;
    m_channels = channels;
    m_bitdepth = bitdepth;
    m_audioLatm = false;
    m_audioPcm = true;
    m_audioExtraData.clear();
    if (changed && IsConnected()) m_audioFormatChanged = true;
}

HRESULT CMmtTlvOutputPin::GetMediaType(int iPosition, CMediaType* pmt)
{
    CheckPointer(pmt, E_POINTER);
    if (iPosition < 0) return E_INVALIDARG;
    if (iPosition > 0) return VFW_S_NO_MORE_ITEMS;
    std::lock_guard<std::mutex> formatLock(m_formatMutex);

    pmt->InitMediaType();

    if (IsVideo()) {
        pmt->SetType(&MEDIATYPE_Video);
        pmt->SetSubtype(&MEDIASUBTYPE_HEVC);
        pmt->SetFormatType(&FORMAT_VideoInfo2);

        ULONG fmtSize = sizeof(VIDEOINFOHEADER2) + static_cast<ULONG>(m_hevcExtradata.size());
        VIDEOINFOHEADER2* vih = reinterpret_cast<VIDEOINFOHEADER2*>(
            pmt->AllocFormatBuffer(fmtSize));
        if (!vih) return E_OUTOFMEMORY;
        ZeroMemory(vih, fmtSize);

        vih->AvgTimePerFrame         = m_videoFrameDuration;
        vih->bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
        vih->bmiHeader.biWidth       = m_width;
        vih->bmiHeader.biHeight      = m_height;
        vih->bmiHeader.biPlanes      = 1;
        vih->bmiHeader.biBitCount    = 24;
        vih->bmiHeader.biCompression = MAKEFOURCC('H','E','V','C');
        vih->bmiHeader.biSizeImage   = m_width * m_height * 3 / 2;
        vih->dwPictAspectRatioX      = m_videoAspectX;
        vih->dwPictAspectRatioY      = m_videoAspectY;
        SetRect(&vih->rcSource, 0, 0, m_width, m_height);
        SetRect(&vih->rcTarget, 0, 0, m_width, m_height);

        // Append VPS+SPS+PPS extradata required by MPC-BE internal HEVC decoder
        if (!m_hevcExtradata.empty()) {
            memcpy(reinterpret_cast<BYTE*>(vih) + sizeof(VIDEOINFOHEADER2),
                   m_hevcExtradata.data(), m_hevcExtradata.size());
        }
    } else if (IsAudio()) {
        pmt->SetType(&MEDIATYPE_Audio);
        pmt->SetSubtype(m_audioPcm ? &MEDIASUBTYPE_PCM :
                        (m_audioLatm ? &MEDIASUBTYPE_MPEG_LOAS : &MEDIASUBTYPE_RAW_AAC1));
        pmt->SetFormatType(&FORMAT_WaveFormatEx);

        const ULONG extraSize = static_cast<ULONG>((m_audioLatm && !m_audioPcm) ? m_audioExtraData.size() : 0);
        const ULONG fmtSize = sizeof(WAVEFORMATEX) + extraSize;
        WAVEFORMATEX* wf = reinterpret_cast<WAVEFORMATEX*>(
            pmt->AllocFormatBuffer(fmtSize));
        if (!wf) return E_OUTOFMEMORY;
        ZeroMemory(wf, fmtSize);

        wf->wFormatTag      = m_audioPcm ? WAVE_FORMAT_PCM :
                              (m_audioLatm ? 0x1602 : 0x00FF);  // WAVE_FORMAT_MPEG_LOAS / WAVE_FORMAT_RAW_AAC1
        wf->nChannels       = static_cast<WORD>(m_channels);
        wf->nSamplesPerSec  = static_cast<DWORD>(m_sampleRate);
        wf->wBitsPerSample  = static_cast<WORD>(m_bitdepth);
        wf->nBlockAlign     = m_audioPcm ? static_cast<WORD>((std::max)(1, (m_channels * m_bitdepth) / 8)) : 1;
        wf->nAvgBytesPerSec = m_audioPcm ? wf->nSamplesPerSec * wf->nBlockAlign : 0;
        wf->cbSize          = static_cast<WORD>(extraSize);

        if (extraSize > 0) {
            memcpy(reinterpret_cast<BYTE*>(wf) + sizeof(WAVEFORMATEX),
                   m_audioExtraData.data(), extraSize);
        }
    } else {
        pmt->SetType(&MEDIATYPE_Subtitle);
        pmt->SetSubtype(&MEDIASUBTYPE_ASS);
        pmt->SetFormatType(&FORMAT_SubtitleInfo);

        static const char kAssHeader[] =
            "[Script Info]\r\n"
            "ScriptType: v4.00+\r\n"
            "WrapStyle: 2\r\n"
            "ScaledBorderAndShadow: yes\r\n"
            "PlayResX: 1920\r\n"
            "PlayResY: 1080\r\n"
            "\r\n"
            "[V4+ Styles]\r\n"
            "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, BackColour, "
            "Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, "
            "Shadow, Alignment, MarginL, MarginR, MarginV, Encoding\r\n"
            "Style: Default,MS Gothic,64,&H00FFFFFF,&H000000FF,&H00000000,&H00000000,"
            "0,0,0,0,100,100,0,0,1,0,0,2,20,20,20,1\r\n"
            "\r\n"
            "[Events]\r\n"
            "Format: ReadOrder, Layer, Style, Name, MarginL, MarginR, MarginV, Effect, Text\r\n";

        const ULONG headerSize = sizeof(kAssHeader) - 1;
        const ULONG fmtSize = sizeof(SUBTITLEINFO) + headerSize;
        auto* info = reinterpret_cast<SUBTITLEINFO*>(pmt->AllocFormatBuffer(fmtSize));
        if (!info) return E_OUTOFMEMORY;
        ZeroMemory(info, fmtSize);
        info->dwOffset = sizeof(SUBTITLEINFO);
        info->IsoLang[0] = 'j';
        info->IsoLang[1] = 'p';
        info->IsoLang[2] = 'n';
        StringCchCopyW(info->TrackName, ARRAYSIZE(info->TrackName),
                       m_trackName.empty() ? L"MMT/TLV Subtitle" : m_trackName.c_str());
        memcpy(reinterpret_cast<BYTE*>(info) + sizeof(SUBTITLEINFO), kAssHeader, headerSize);
    }

    pmt->SetTemporalCompression(IsVideo() ? TRUE : FALSE);
    if (IsAudio() && m_audioPcm) {
        const LONG blockAlign = (std::max)(1, (m_channels * m_bitdepth) / 8);
        pmt->SetSampleSize(blockAlign);
    } else {
        pmt->SetVariableSize();
    }
    return S_OK;
}

HRESULT CMmtTlvOutputPin::CheckMediaType(const CMediaType* pmt)
{
    if (IsVideo()) {
        if (*pmt->Type()    != MEDIATYPE_Video)    return VFW_E_TYPE_NOT_ACCEPTED;
        if (*pmt->Subtype() != MEDIASUBTYPE_HEVC)  return VFW_E_TYPE_NOT_ACCEPTED;
    } else if (IsAudio()) {
        if (*pmt->Type()    != MEDIATYPE_Audio)       return VFW_E_TYPE_NOT_ACCEPTED;
        const GUID expectedSubtype = m_audioPcm ? MEDIASUBTYPE_PCM :
                                     (m_audioLatm ? MEDIASUBTYPE_MPEG_LOAS : MEDIASUBTYPE_RAW_AAC1);
        if (*pmt->Subtype() != expectedSubtype)
            return VFW_E_TYPE_NOT_ACCEPTED;
    } else {
        if (*pmt->Type()    != MEDIATYPE_Subtitle) return VFW_E_TYPE_NOT_ACCEPTED;
        if (*pmt->Subtype() != MEDIASUBTYPE_ASS)   return VFW_E_TYPE_NOT_ACCEPTED;
    }
    return S_OK;
}

HRESULT CMmtTlvOutputPin::CompleteConnect(IPin* pReceivePin)
{
    HRESULT hr = CBaseOutputPin::CompleteConnect(pReceivePin);
    if (FAILED(hr))
        return hr;

    if (IsAudio() && m_Connected) {
        CMediaType mt;
        if (SUCCEEDED(ConnectionMediaType(&mt))) {
            const WAVEFORMATEX* wf = reinterpret_cast<const WAVEFORMATEX*>(mt.Format());
            LogPinMsg(L"MMT/TLV Audio CompleteConnect: streamIndex=%d output=%s subtype=%08lX channels=%u rate=%lu bits=%u block=%u avg=%lu fixed=%d sampleSize=%lu\n",
                      m_audioStreamIndex,
                      m_audioPcm ? L"PCM" : (m_audioLatm ? L"LATM" : L"ADTS"),
                      mt.Subtype()->Data1,
                      wf ? wf->nChannels : 0,
                      wf ? wf->nSamplesPerSec : 0,
                      wf ? wf->wBitsPerSample : 0,
                      wf ? wf->nBlockAlign : 0,
                      wf ? wf->nAvgBytesPerSec : 0,
                      mt.IsFixedSize() ? 1 : 0,
                      mt.GetSampleSize());
        }
    }
    return hr;
}

HRESULT CMmtTlvOutputPin::DecideBufferSize(IMemAllocator* pAlloc, ALLOCATOR_PROPERTIES* pprop)
{
    if (!pAlloc || !pprop) return E_POINTER;
    ALLOCATOR_PROPERTIES actual{};
    const bool isVideo = IsVideo();
    const bool isSubtitle = IsSubtitle();
    bool audioPcm = false;
    {
        std::lock_guard<std::mutex> formatLock(m_formatMutex);
        audioPcm = m_audioPcm;
    }
    pprop->cbBuffer = isVideo
        ? kVideoBufferBytes
        : (isSubtitle ? 256 * 1024 : (audioPcm ? 256 * 1024 : 64 * 1024));
    pprop->cBuffers  = isVideo ? kVideoBuffers : 64;
    pprop->cbAlign   = 1;
    pprop->cbPrefix  = 0;
    HRESULT hr = pAlloc->SetProperties(pprop, &actual);
    LogPinMsg(L"MMT/TLV %s DecideBufferSize: hr=0x%08X requested=%ldx%ld actual=%ldx%ld\n",
              IsVideo() ? L"Video" : (IsAudio() ? L"Audio" : L"Subtitle"),
              hr,
              pprop->cBuffers,
              pprop->cbBuffer,
              actual.cBuffers,
              actual.cbBuffer);
    if (FAILED(hr)) return hr;
    if (actual.cbBuffer < pprop->cbBuffer || actual.cBuffers < 1) return E_FAIL;
    return S_OK;
}

HRESULT CMmtTlvOutputPin::OnReceiveResult(void* context, HRESULT result)
{
    // A downstream state transition may reject a sample temporarily. Keeping
    // that result in COutputQueue would discard every later sample and EOS.
    if (result == VFW_E_WRONG_STATE || result == S_FALSE)
        return S_OK;

    auto* pin = static_cast<CMmtTlvOutputPin*>(context);
    // Unused audio branches are deliberately suppressed by DeliverSample.
    // A failed video/subtitle branch instead needs a graph-visible abort,
    // including when the failure happens on the final queued sample.
    if (FAILED(result) && !pin->IsAudio())
        pin->Filter()->NotifyEvent(EC_ERRORABORT, result, 0);
    return result;
}

HRESULT CMmtTlvOutputPin::Active()
{
    ClearAccum();
    m_firstSample = true;
    m_logNextSample = false;
    m_waitForVideoRap = false;
    m_droppedUntilRap = 0;
    m_droppedBeforeSegment = 0;
    m_lastDeliveredPts = -1;
    m_videoFirstWallMs = 0;
    m_videoFirstPts = -1;
    m_videoLastPts = -1;
    m_consecutiveDeliveryFailures = 0;
    m_deliverySuppressed = false;

    HRESULT hr = CBaseOutputPin::Active();
    if (FAILED(hr)) return hr;

    delete m_pQueue;
    m_pQueue = nullptr;

    if (m_Connected) {
        // All pins (including subtitle) use a queued delivery thread. The
        // downstream Receive() can block for clock/decoder pacing (e.g. a
        // subtitle renderer holding a future-timestamped sample until its
        // presentation time); without a queue that block would freeze the demux
        // thread and starve the video/audio queues, stalling playback right
        // before a caption appears.
        m_pQueue = new COutputQueue(
            m_Connected,
            &hr,
            FALSE,  // force queued delivery; downstream Receive() can block for clock/decoder pacing
            TRUE,
            1,
            FALSE,
            m_isVideo ? 256 : 512,
            THREAD_PRIORITY_NORMAL,
            false,
            OnReceiveResult,
            this);
        if (FAILED(hr)) {
            delete m_pQueue;
            m_pQueue = nullptr;
            return hr;
        }
    }

    LogPinDetail(L"MMT/TLV %s pin Active: queued delivery %s\n",
              PinKindName(m_kind),
              m_pQueue ? L"enabled" : L"disabled");
    return S_OK;
}

HRESULT CMmtTlvOutputPin::Inactive()
{
    delete m_pQueue;
    m_pQueue = nullptr;
    m_accum.clear();
    return CBaseOutputPin::Inactive();
}

HRESULT CMmtTlvOutputPin::DeliverBeginFlush()
{
    if (m_pQueue) {
        m_pQueue->BeginFlush();
        return S_OK;
    }
    return CBaseOutputPin::DeliverBeginFlush();
}

HRESULT CMmtTlvOutputPin::DeliverEndFlush()
{
    // The flush ends the state the failures were observed in, so let the pin
    // prove itself again instead of staying suppressed for the whole session.
    m_consecutiveDeliveryFailures = 0;
    m_deliverySuppressed = false;
    if (m_pQueue) {
        m_pQueue->EndFlush();
        return S_OK;
    }
    return CBaseOutputPin::DeliverEndFlush();
}

HRESULT CMmtTlvOutputPin::DeliverNewSegment(REFERENCE_TIME tStart, REFERENCE_TIME tStop, double dRate)
{
    m_consecutiveDeliveryFailures = 0;
    m_deliverySuppressed = false;
    if (m_pQueue) {
        m_pQueue->NewSegment(tStart, tStop, dRate);
        return S_OK;
    }
    return CBaseOutputPin::DeliverNewSegment(tStart, tStop, dRate);
}

bool CMmtTlvOutputPin::AcceptsSamples()
{
    return IsConnected() && !m_deliverySuppressed;
}

HRESULT CMmtTlvOutputPin::DeliverSample(
    bool keyframe, REFERENCE_TIME pts, REFERENCE_TIME dts,
    bool isFirstFragment, bool isLastFragment,
    const uint8_t* data, size_t size, bool preroll)
{
    if (!AcceptsSamples()) return S_FALSE;

    static volatile LONG s_videoSamples = 0;
    static volatile LONG s_audioSamples = 0;
    static std::atomic<LONGLONG> s_lastVideoPtsMs{-1};
    static std::atomic<LONGLONG> s_lastAudioPtsMs{-1};

    constexpr size_t kMaxAccumBytes = 16 * 1024 * 1024;
    if (isFirstFragment) {
        ClearAccum();
        m_accumActive = true;
        m_accumPts = pts;
        m_accumDts = dts;
        m_accumKey = keyframe;
        m_accumPreroll = preroll;
    } else if (!m_accumActive) {
        return S_OK;
    }

    if (size > kMaxAccumBytes || m_accum.size() > kMaxAccumBytes - size) {
        LogPinMsg(L"MMT/TLV %s fragment accumulation exceeded cap (%zu + %zu bytes); dropping AU\n",
                  IsVideo() ? L"Video" : (IsAudio() ? L"Audio" : L"Subtitle"),
                  m_accum.size(), size);
        ClearAccum();
        return S_OK;
    }

    m_accum.insert(m_accum.end(), data, data + size);

    if (!isLastFragment)
        return S_OK;

    // --- complete AU: allocate and deliver ---
    if (m_accum.empty()) { ClearAccum(); return S_OK; }

    // dantto4k may report only some RAP frames as keyframes; detect all HEVC
    // IRAP NAL units so seek recovery starts from a decodable access point.
    if (m_isVideo && !m_accumKey) {
        const uint8_t* p = m_accum.data();
        size_t sz = m_accum.size();
        for (size_t i = 0; i + 4 <= sz; ) {
            if (p[i] == 0 && p[i+1] == 0) {
                size_t naluStart = 0;
                if (p[i+2] == 1) {
                    naluStart = i + 3;
                } else if (i + 5 <= sz && p[i+2] == 0 && p[i+3] == 1) {
                    naluStart = i + 4;
                }
                if (naluStart > 0 && naluStart < sz) {
                    uint8_t nalType = (p[naluStart] >> 1) & 0x3F;
                    if (IsHevcRapNal(nalType)) {
                        m_accumKey = true;
                        break;
                    }
                    i = naluStart + 1;
                    continue;
                }
            }
            i++;
        }
    }

    if (m_isVideo && m_waitForVideoRap && !m_accumKey) {
        LONG dropped = ++m_droppedUntilRap;
        if (dropped <= 5 || (dropped % 10) == 0) {
            LogPinDetail(L"MMT/TLV Video dropping non-RAP while waiting for RAP #%ld: size=%zu, pts=%I64d ms, dts=%I64d ms\n",
                      dropped, m_accum.size(), m_accumPts / 10000, m_accumDts / 10000);
        }
        ClearAccum();
        return S_OK;
    }

    if (m_isVideo && m_waitForVideoRap && m_accumKey) {
        LogPinDetail(L"MMT/TLV Video RAP reached: dropped=%ld, pts=%I64d ms, dts=%I64d ms\n",
                  m_droppedUntilRap, m_accumPts / 10000, m_accumDts / 10000);
        m_waitForVideoRap = false;
        Filter()->NotifyVideoRap(m_accumPts);
    }

    if (!m_isVideo && Filter()->IsWaitingForVideoRap()) {
        LONG dropped = ++m_droppedUntilRap;
        if (dropped <= 5 || (dropped % 30) == 0) {
            LogPinDetail(L"MMT/TLV Audio dropping while waiting for video RAP #%ld: size=%zu, pts=%I64d ms, dts=%I64d ms\n",
                      dropped, m_accum.size(), m_accumPts / 10000, m_accumDts / 10000);
        }
        ClearAccum();
        return S_OK;
    }

    const REFERENCE_TIME timeOffset = Filter()->GetSegmentTimeOffset();
    if (timeOffset > 0) {
        if (m_accumPts >= 0 && m_accumPts < timeOffset) {
            LONG dropped = ++m_droppedBeforeSegment;
            if (dropped <= 5 || (dropped % 30) == 0) {
                LogPinDetail(L"MMT/TLV %s dropping pre-segment sample #%ld: pts=%I64d ms, offset=%I64d ms, size=%zu\n",
                          IsVideo() ? L"Video" : (IsAudio() ? L"Audio" : L"Subtitle"),
                          dropped,
                          m_accumPts / 10000,
                          timeOffset / 10000,
                          m_accum.size());
            }
            ClearAccum();
            return S_OK;
        }
        m_accumPts = SubtractTimeOffset(m_accumPts, timeOffset);
        m_accumDts = SubtractTimeOffset(m_accumDts, timeOffset);
    }

    LONG sampleNo = InterlockedIncrement(m_isVideo ? &s_videoSamples : &s_audioSamples);
    const ULONGLONG tBufferStart = GetTickCount64();

    IMediaSample* pSample = nullptr;
    HRESULT hr = GetDeliveryBuffer(&pSample, nullptr, nullptr, 0);
    const ULONGLONG tBufferEnd = GetTickCount64();
    if (FAILED(hr)) { ClearAccum(); return hr; }

    BYTE* pBuf = nullptr;
    hr = pSample->GetPointer(&pBuf);
    LONG bufLen = pSample->GetSize();

    if (FAILED(hr) || !pBuf || bufLen < 0 || m_accum.size() > static_cast<size_t>(bufLen)) {
        LogPinMsg(L"MMT/TLV %s sample buffer error/too large: hr=0x%08X size=%zu, buffer=%ld, dropping pts=%I64d ms\n",
                  IsVideo() ? L"Video" : (IsAudio() ? L"Audio" : L"Subtitle"),
                  hr,
                  m_accum.size(),
                  bufLen,
                  m_accumPts / 10000);
        pSample->Release();
        ClearAccum();
        return FAILED(hr) ? hr : S_OK;
    }

    bool videoFmtChanged = false;
    bool audioFmtChanged = false;
    {
        std::lock_guard<std::mutex> formatLock(m_formatMutex);
        videoFmtChanged = m_isVideo && m_videoFormatChanged;
        audioFmtChanged = IsAudio() && m_audioFormatChanged;
    }
    if (videoFmtChanged) {
        CMediaType updated;
        hr = GetMediaType(0, &updated);
        const HRESULT accept = (SUCCEEDED(hr) && m_Connected)
            ? m_Connected->QueryAccept(&updated) : E_FAIL;
        if (accept == S_OK) {
            hr = pSample->SetMediaType(&updated);
            if (SUCCEEDED(hr)) {
                CAutoLock pinLock(m_pLock);
                hr = CBaseOutputPin::SetMediaType(&updated);
            }
            if (FAILED(hr)) { pSample->Release(); ClearAccum(); return hr; }
        } else {
            LogPinMsg(L"MMT/TLV Video format change rejected: QueryAccept=0x%08X; keeping the current type\n",
                      accept);
        }
        std::lock_guard<std::mutex> formatLock(m_formatMutex);
        m_videoFormatChanged = false;
    }
    if (audioFmtChanged) {
        {
            std::lock_guard<std::mutex> formatLock(m_formatMutex);
            m_audioFormatChanged = false;
        }
        CMediaType updated;
        if (SUCCEEDED(GetMediaType(0, &updated))) {
            const HRESULT accept = m_Connected ? m_Connected->QueryAccept(&updated) : E_FAIL;
            if (accept == S_OK) {
                hr = pSample->SetMediaType(&updated);
                if (SUCCEEDED(hr)) {
                    CAutoLock pinLock(m_pLock);
                    hr = CBaseOutputPin::SetMediaType(&updated);
                }
                if (FAILED(hr)) { pSample->Release(); ClearAccum(); return hr; }
            } else {
                GUID currentSubtype{};
                {
                    CAutoLock pinLock(m_pLock);
                    currentSubtype = *m_mt.Subtype();
                }
                if (*updated.Subtype() != currentSubtype) {
                    {
                        std::lock_guard<std::mutex> formatLock(m_formatMutex);
                        m_audioFormatChanged = true;
                    }
                    m_deliverySuppressed = true;
                    LogPinMsg(L"MMT/TLV Audio container change rejected: streamIndex=%d QueryAccept=0x%08X; suppressing incompatible samples\n",
                              m_audioStreamIndex, accept);
                    pSample->Release();
                    ClearAccum();
                    return VFW_E_TYPE_NOT_ACCEPTED;
                }
            }
            std::lock_guard<std::mutex> formatLock(m_formatMutex);
            LogPinMsg(L"MMT/TLV Audio format change: streamIndex=%d, format=%s, channels=%d, rate=%d, extra=%zu, QueryAccept=0x%08X\n",
                      m_audioStreamIndex,
                      m_audioPcm ? L"PCM" : (m_audioLatm ? L"LATM" : L"ADTS"),
                      m_channels,
                      m_sampleRate,
                      m_audioExtraData.size(),
                      accept);
        }
    }
    memcpy(pBuf, m_accum.data(), m_accum.size());
    pSample->SetActualDataLength(static_cast<LONG>(m_accum.size()));

    if (m_accumPts != -1) {
        REFERENCE_TIME rtStart = m_accumPts;
        REFERENCE_TIME rtEnd;
        if (m_isVideo) {
            rtEnd = rtStart + m_videoFrameDuration;
        } else if (m_audioPcm) {
            const int blockAlign = (std::max)(1, (m_channels * m_bitdepth) / 8);
            const size_t samples = m_accum.size() / static_cast<size_t>(blockAlign);
            const REFERENCE_TIME rtDuration = (m_sampleRate > 0)
                ? static_cast<REFERENCE_TIME>(samples * 10000000LL / m_sampleRate)
                : 0;
            rtEnd = rtStart + rtDuration;
        } else {
            // Calculate correct audio frame duration (1024 samples at m_sampleRate) to avoid gaps
            REFERENCE_TIME rtDuration = (m_sampleRate > 0)
                ? (1024 * 10000000LL / m_sampleRate) : 213333;
            rtEnd = rtStart + rtDuration;
        }
        pSample->SetTime(&rtStart, &rtEnd);
    }

    const bool wasFirstSample = m_firstSample;
    const REFERENCE_TIME previousDeliveredPts = m_lastDeliveredPts;
    const bool timestampDiscontinuity =
        !m_isVideo &&
        previousDeliveredPts >= 0 &&
        m_accumPts >= 0 &&
        (m_accumPts < previousDeliveredPts ||
         m_accumPts - previousDeliveredPts > kDiscontinuityGap);
    const bool sampleDiscontinuity = wasFirstSample || timestampDiscontinuity;
    pSample->SetSyncPoint(m_isVideo
        ? (m_accumKey ? TRUE : FALSE)
        : TRUE);
    pSample->SetPreroll(m_accumPreroll ? TRUE : FALSE);
    pSample->SetDiscontinuity(sampleDiscontinuity ? TRUE : FALSE);
    m_firstSample = false;

    const ULONGLONG tDeliverStart = GetTickCount64();
    if (m_pQueue) {
        hr = m_pQueue->Receive(pSample);
    } else {
        hr = Deliver(pSample);
        pSample->Release();
    }
    const ULONGLONG tDeliverEnd = GetTickCount64();

    // Audio only: a video or subtitle pin that fails transiently (a wrong-state
    // Receive around a stop) must keep trying, or the picture would stay frozen
    // until the next flush. An unused audio pin is the one that costs real work.
    //
    // A state error says the graph is stopping, not that this pin is unused: a
    // stop raises it on every pin, the played one included, and suppressing that
    // one would leave the next run silent until something flushed it.
    if (IsAudio() && hr != VFW_E_WRONG_STATE && hr != VFW_E_NOT_CONNECTED) {
        if (SUCCEEDED(hr)) {
            m_consecutiveDeliveryFailures = 0;
        } else if (++m_consecutiveDeliveryFailures >= kMaxConsecutiveDeliveryFailures &&
                   !m_deliverySuppressed) {
            m_deliverySuppressed = true;
            LogPinMsg(L"MMT/TLV Audio pin stopped producing: %ld consecutive delivery failures, last hr=0x%08X, streamIndex=%d\n",
                      m_consecutiveDeliveryFailures,
                      hr,
                      m_audioStreamIndex);
        }
    }

    const ULONGLONG bufferMs = tBufferEnd - tBufferStart;
    const ULONGLONG deliverMs = tDeliverEnd - tDeliverStart;
    LONGLONG videoFrameStepMs = 0;
    LONGLONG videoDriftMs = 0;
    LONGLONG sampleStepMs = 0;
    LONGLONG avDeltaMs = 0;
    const LONGLONG samplePtsMs = (m_accumPts >= 0) ? (m_accumPts / 10000) : -1;
    const LONGLONG timelinePtsMs = (m_accumPts >= 0)
        ? ((m_accumPts + Filter()->GetSegmentStart()) / 10000)
        : -1;
    if (previousDeliveredPts >= 0 && m_accumPts >= 0)
        sampleStepMs = (m_accumPts - previousDeliveredPts) / 10000;
    m_lastDeliveredPts = m_accumPts;
    // One AAC frame is 21.3ms at 48kHz, so a step past 32ms is a hole the
    // renderer hears. Pair this with the handler's arrival gap: a gap in both
    // came from upstream, a gap only here was lost inside this filter.
    if (IsAudio() && previousDeliveredPts >= 0 && sampleStepMs > 32) {
        LogPinMsg(L"MMT/TLV Audio delivery gap: streamIndex=%d, %I64d ms -> %I64d ms (step %I64d ms), disc=%d\n",
                  m_audioStreamIndex,
                  previousDeliveredPts / 10000,
                  m_accumPts / 10000,
                  sampleStepMs,
                  sampleDiscontinuity);
    }
    if (m_isVideo && m_accumPts >= 0) {
        if (m_videoFirstWallMs == 0) {
            m_videoFirstWallMs = tDeliverEnd;
            m_videoFirstPts = m_accumPts;
        }
        if (m_videoLastPts >= 0)
            videoFrameStepMs = (m_accumPts - m_videoLastPts) / 10000;
        m_videoLastPts = m_accumPts;

        const LONGLONG wallElapsedMs = static_cast<LONGLONG>(tDeliverEnd - m_videoFirstWallMs);
        const LONGLONG mediaElapsedMs = (m_accumPts - m_videoFirstPts) / 10000;
        videoDriftMs = wallElapsedMs - mediaElapsedMs;
    }
    if (m_isVideo) {
        const LONGLONG audioPtsMs = s_lastAudioPtsMs.load(std::memory_order_relaxed);
        avDeltaMs = (audioPtsMs >= 0 && samplePtsMs >= 0) ? (samplePtsMs - audioPtsMs) : 0;
        if (samplePtsMs >= 0)
            s_lastVideoPtsMs.store(samplePtsMs, std::memory_order_relaxed);
    } else if (IsAudio()) {
        const LONGLONG videoPtsMs = s_lastVideoPtsMs.load(std::memory_order_relaxed);
        avDeltaMs = (videoPtsMs >= 0 && samplePtsMs >= 0) ? (videoPtsMs - samplePtsMs) : 0;
        if (samplePtsMs >= 0)
            s_lastAudioPtsMs.store(samplePtsMs, std::memory_order_relaxed);
    }
    const bool forceLog = m_logNextSample;
    m_logNextSample = false;
    const bool logFailure = FAILED(hr) && m_isVideo;
    const bool traceSample = MmtTlvIsPlaybackTraceTimeMs(samplePtsMs) ||
                             MmtTlvIsPlaybackTraceTimeMs(timelinePtsMs);
    if (traceSample && (m_isVideo || IsAudio())) {
        LogPinMsg(L"MMT/TLV TRACE %s sample #%ld: hr=0x%08X, size=%zu, pts=%I64d ms, timeline=%I64d ms, dts=%I64d ms, step=%I64d ms, avDelta=%I64d ms, key=%d, disc=%d, getbuf=%I64u ms, deliver=%I64u ms, wall=%I64u ms\n",
                  m_isVideo ? L"Video" : L"Audio",
                  sampleNo,
                  hr,
                  m_accum.size(),
                  samplePtsMs,
                  timelinePtsMs,
                  m_accumDts / 10000,
                  sampleStepMs,
                  avDeltaMs,
                  m_accumKey,
                  sampleDiscontinuity,
                  bufferMs,
                  deliverMs,
                  tDeliverEnd);
    }
    if (forceLog || sampleNo <= 10 || (sampleNo % 100) == 0 || bufferMs >= 20 || deliverMs >= 20 || logFailure) {
        if (m_isVideo) {
            LogPinDetail(L"MMT/TLV Video DeliverSample #%ld: hr=0x%08X, size=%zu, pts=%I64d ms, dts=%I64d ms, key=%d, disc=%d, getbuf=%I64u ms, deliver=%I64u ms, frameStep=%I64d ms, drift=%I64d ms\n",
                      sampleNo,
                      hr,
                      m_accum.size(),
                      m_accumPts / 10000,
                      m_accumDts / 10000,
                      m_accumKey,
                      sampleDiscontinuity,
                      bufferMs,
                      deliverMs,
                      videoFrameStepMs,
                      videoDriftMs);
        } else {
            LogPinDetail(L"MMT/TLV Audio DeliverSample #%ld: hr=0x%08X, streamIndex=%d, format=%s, channels=%d, size=%zu, pts=%I64d ms, dts=%I64d ms, key=%d, disc=%d, getbuf=%I64u ms, deliver=%I64u ms\n",
                      sampleNo,
                      hr,
                      m_audioStreamIndex,
                      m_audioPcm ? L"PCM" : (m_audioLatm ? L"LATM" : L"ADTS"),
                      m_channels,
                      m_accum.size(),
                      m_accumPts / 10000,
                      m_accumDts / 10000,
                      m_accumKey,
                      sampleDiscontinuity,
                      bufferMs,
                      deliverMs);
        }
    }

    ClearAccum();

    return hr;
}

HRESULT CMmtTlvOutputPin::DeliverTextSample(REFERENCE_TIME start, REFERENCE_TIME stop,
                                            const char* text, size_t size)
{
    if (!IsConnected() || !IsSubtitle() || !text || size == 0) {
        LogPinMsg(L"MMT/TLV Subtitle DeliverTextSample skipped: connected=%d subtitle=%d text=%d size=%zu start=%I64d ms stop=%I64d ms\n",
                  IsConnected() ? 1 : 0,
                  IsSubtitle() ? 1 : 0,
                  text ? 1 : 0,
                  size,
                  start / 10000,
                  stop / 10000);
        return S_OK;
    }

    static volatile LONG s_subtitleSamples = 0;
    LONG sampleNo = InterlockedIncrement(&s_subtitleSamples);

    IMediaSample* pSample = nullptr;
    HRESULT hr = GetDeliveryBuffer(&pSample, nullptr, nullptr, 0);
    if (FAILED(hr))
        return hr;

    BYTE* pBuf = nullptr;
    hr = pSample->GetPointer(&pBuf);
    LONG bufLen = pSample->GetSize();
    if (FAILED(hr) || !pBuf || bufLen < 0 || size > static_cast<size_t>(bufLen)) {
        pSample->Release();
        LogPinMsg(L"MMT/TLV Subtitle sample buffer error/too large: hr=0x%08X size=%zu, buffer=%ld\n", hr, size, bufLen);
        return FAILED(hr) ? hr : S_OK;
    }

    memcpy(pBuf, text, size);
    pSample->SetActualDataLength(static_cast<LONG>(size));
    pSample->SetTime(&start, &stop);
    pSample->SetSyncPoint(TRUE);
    pSample->SetPreroll(FALSE);
    pSample->SetDiscontinuity(m_firstSample ? TRUE : FALSE);
    m_firstSample = false;

    if (m_pQueue) {
        hr = m_pQueue->Receive(pSample);
    } else {
        hr = Deliver(pSample);
        pSample->Release();
    }

    if (sampleNo <= 160 || FAILED(hr)) {
        int chars = MultiByteToWideChar(CP_UTF8, 0, text, static_cast<int>(size), nullptr, 0);
        std::wstring preview;
        if (chars > 0) {
            preview.resize(static_cast<size_t>(chars));
            MultiByteToWideChar(CP_UTF8, 0, text, static_cast<int>(size), preview.data(), chars);
            if (preview.size() > 64)
                preview.resize(64);
        } else {
            preview = L"<utf8-convert-failed>";
        }
        LogPinMsg(L"MMT/TLV Subtitle DeliverTextSample #%ld: hr=0x%08X, size=%zu, start=%I64d ms, stop=%I64d ms, text=\"%s\"\n",
                  sampleNo, hr, size, start / 10000, stop / 10000, preview.c_str());
    }
    return hr;
}

HRESULT CMmtTlvOutputPin::DeliverEOS()
{
    if (!IsConnected()) return S_OK;
    if (m_pQueue) {
        m_pQueue->EOS();
        return S_OK;
    }
    return DeliverEndOfStream();
}

STDMETHODIMP CMmtTlvOutputPin::Notify(IBaseFilter* pSender, Quality q)
{
    UNREFERENCED_PARAMETER(pSender);
    UNREFERENCED_PARAMETER(q);
    return E_NOTIMPL;
}
