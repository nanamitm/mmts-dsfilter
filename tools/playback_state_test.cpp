// Exercises production callbacks and queued DirectShow samples without a decoder.
#include <streams.h>
#include <dvdmedia.h>
#include "DsHandler.h"
#include "MmtTlvOutputPin.h"
#include "SubtitleFileIndex.h"
#define private public
#include "MmtTlvSplitter.h"
#undef private
#include "../src/MmtTlvSplitter.cpp"
#include <iostream>
#include <mutex>
#include <thread>
#include <limits>
#include "mpt.h"
#include "plt.h"
#include "mhStreamIdentificationDescriptor.h"
#include "mhAudioComponentDescriptor.h"

static unsigned checks = 0;
static void require(bool condition, const char* message) {
    ++checks;
    if (!condition) throw std::runtime_error(message);
}
static bool waitFor(const std::function<bool()>& condition) {
    const ULONGLONG end = GetTickCount64() + 3000;
    do { if (condition()) return true; Sleep(1); } while (GetTickCount64() < end);
    return false;
}
struct Captured {
    REFERENCE_TIME pts; bool preroll; bool discontinuity;
    REFERENCE_TIME stop; REFERENCE_TIME framePeriod; DWORD aspectX; DWORD aspectY;
    WORD channels; // from an attached WAVEFORMATEX, 0 when the sample carried none
    LONG width, height; // from an attached video type
};
class CapturePin : public CBaseInputPin {
public:
    CapturePin(CBaseFilter* filter, CCritSec* lock, HRESULT* hr)
        : CBaseInputPin(NAME("Capture input"), filter, lock, hr, L"Input") {}
    HRESULT CheckMediaType(const CMediaType*) override { return S_OK; }
    std::atomic<unsigned> begins{0};
    std::atomic<bool> rejectTypeChanges{false};
    STDMETHODIMP QueryAccept(const AM_MEDIA_TYPE* type) override {
        return rejectTypeChanges ? S_FALSE : CBaseInputPin::QueryAccept(type);
    }
    std::atomic<bool> failReceive{false}; // Stand in for a connected pin nothing plays.
    std::atomic<HRESULT> receiveResult{S_OK};
    std::atomic<unsigned> receiveCalls{0}, ends{0}, segments{0};
    std::atomic<double> segmentRate{0};
    STDMETHODIMP BeginFlush() override { ++begins; return CBaseInputPin::BeginFlush(); }
    STDMETHODIMP NewSegment(REFERENCE_TIME start, REFERENCE_TIME stop, double rate) override {
        segmentRate = rate; ++segments;
        return CBaseInputPin::NewSegment(start, stop, rate);
    }
    STDMETHODIMP EndOfStream() override { ++ends; return S_OK; }
    STDMETHODIMP Receive(IMediaSample* sample) override {
        const HRESULT result = failReceive ? E_FAIL : receiveResult.load();
        ++receiveCalls;
        if (result != S_OK) return result;
        REFERENCE_TIME start, stop;
        const HRESULT hr = sample->GetTime(&start, &stop);
        if (FAILED(hr)) return hr;
        std::lock_guard<std::mutex> guard(mutex);
        REFERENCE_TIME period=0; DWORD aspectX=0, aspectY=0; WORD channels=0; LONG width=0, height=0;
        AM_MEDIA_TYPE* updated=nullptr;
        if (sample->GetMediaType(&updated)==S_OK && updated) {
            if (updated->formattype==FORMAT_VideoInfo2 && updated->cbFormat>=sizeof(VIDEOINFOHEADER2)) {
                const auto* video=reinterpret_cast<const VIDEOINFOHEADER2*>(updated->pbFormat);
                period=video->AvgTimePerFrame; aspectX=video->dwPictAspectRatioX; aspectY=video->dwPictAspectRatioY;
                width=video->bmiHeader.biWidth; height=video->bmiHeader.biHeight;
            } else if (updated->formattype==FORMAT_WaveFormatEx && updated->cbFormat>=sizeof(WAVEFORMATEX)) {
                channels=reinterpret_cast<const WAVEFORMATEX*>(updated->pbFormat)->nChannels;
            }
            DeleteMediaType(updated);
        }
        samples.push_back({start, sample->IsPreroll() == S_OK, sample->IsDiscontinuity() == S_OK,
                           stop, period, aspectX, aspectY, channels, width, height});
        return S_OK;
    }
    std::vector<Captured> snapshot() {
        std::lock_guard<std::mutex> guard(mutex); return samples;
    }
private:
    std::mutex mutex;
    std::vector<Captured> samples;
};
class CaptureFilter : public CBaseFilter {
public:
    DECLARE_IUNKNOWN;
    explicit CaptureFilter(HRESULT* hr) : CBaseFilter(L"Capture", nullptr, &lock, GUID_NULL) {
        pin = new CapturePin(this, &lock, hr);
    }
    ~CaptureFilter() { delete pin; }
    int GetPinCount() override { return 1; }
    CBasePin* GetPin(int n) override { return n == 0 ? pin : nullptr; }
    CapturePin* pin;
private:
    CCritSec lock;
};
struct Fixture {
    CMmtTlvSplitter* filter;
    CaptureFilter* sink;
    CaptureFilter* audioSink;
    CMmtTlvOutputPin* audio;
    CMmtTlvOutputPin* video;
    Fixture() {
        HRESULT hr = S_OK;
        filter = new CMmtTlvSplitter(nullptr, &hr); filter->NonDelegatingAddRef();
        sink = new CaptureFilter(&hr); sink->NonDelegatingAddRef();
        require(SUCCEEDED(hr), "construct filters");
        filter->m_handler.setKnownVideoStreams({{0, 0x100, 0, 3840, 2160, true},
                                               {2, 0x102, 1, 1920, 1080, true}});
        filter->m_handler.setKnownAudioStreams({{1, 0x101, 0x10, 48000, 2, false, {}},
                                               {3, 0x103, 0x11, 48000, 2, false, {}}});
        filter->CreatePins(); video = filter->m_pins.front();
        audio = filter->m_pins[1];
        audioSink = new CaptureFilter(&hr); audioSink->NonDelegatingAddRef();
        require(SUCCEEDED(audio->Connect(audioSink->pin, nullptr)), "connect audio branch");
        require(SUCCEEDED(audio->Active()), "activate queued audio");
        require(SUCCEEDED(video->Connect(sink->pin, nullptr)), "connect real output pin");
        IMemAllocator* allocator = nullptr;
        require(SUCCEEDED(sink->pin->GetAllocator(&allocator)), "get negotiated allocator");
        ALLOCATOR_PROPERTIES request{8, 4096, 1, 0}, actual{};
        hr = allocator->SetProperties(&request, &actual); allocator->Release();
        require(SUCCEEDED(hr), "use small fixture buffers");
        require(SUCCEEDED(video->Active()), "activate queued output");
    }
    ~Fixture() {
        filter->Stop(); video->Disconnect(); sink->pin->Disconnect();
        audio->Disconnect(); audioSink->pin->Disconnect();
        sink->NonDelegatingRelease(); audioSink->NonDelegatingRelease(); filter->NonDelegatingRelease();
    }
    void feed(double pts, double dts, bool rap) {
        MmtTlv::MmtStream stream(0x100);
        MmtTlv::MfuData mfu{};
        mfu.pts = static_cast<uint64_t>(pts * 90000);
        mfu.dts = static_cast<uint64_t>(dts * 90000);
        mfu.keyframe = false; // Exercise the pin's IRAP NAL detection too.
        mfu.isFirstFragment = mfu.isLastFragment = true;
        mfu.data = {0, 0, 1, static_cast<uint8_t>(rap ? 0x26 : 0x02), 1, 0x80};
        filter->m_handler.onVideoData(stream, mfu);
    }
    void count(size_t expected) {
        require(waitFor([&] { return sink->pin->snapshot().size() == expected; }), "queued sample delivery");
    }
};
static void makeMap(const std::wstring& media) {
    std::ofstream file(media, std::ios::binary);
    const std::string bytes(100000, '\0'); file.write(bytes.data(), bytes.size()); file.close();
    std::ofstream map(SidecarMapPathFor(media), std::ios::binary);
    auto pod = [&](auto value) { map.write(reinterpret_cast<const char*>(&value), sizeof(value)); };
    map.write("MMTSMAP3", 8); pod(uint32_t{3}); pod(uint32_t{0}); pod(uint64_t{100000});
    pod(int64_t{90000}); pod(int64_t{1000000}); pod(int64_t{1090000});
    pod(uint32_t{0}); pod(uint32_t{0}); pod(uint32_t{3}); pod(uint32_t{0});
    for (int i = 0; i < 3; ++i) { pod(int64_t{1000000} + i * 30000); pod(uint64_t{1000} + i * 30000); }
}
struct WorkerState { HANDLE stop; std::atomic<bool> exited{false}; };
static DWORD WINAPI waitingWorker(LPVOID context) {
    auto& state = *static_cast<WorkerState*>(context);
    WaitForSingleObject(state.stop, INFINITE); state.exited = true; return 0;
}

// Use the real graph event sink: queue failures can occur after the producer
// has already queued its final sample/EOS, with no later Receive to see them.
struct EventGraph {
    IFilterGraph* graph{nullptr};
    IMediaEvent* events{nullptr};
    IBaseFilter* source;
    explicit EventGraph(IBaseFilter* filter) : source(filter) {
        require(SUCCEEDED(CoCreateInstance(CLSID_FilterGraph, nullptr, CLSCTX_INPROC_SERVER,
            IID_IFilterGraph, reinterpret_cast<void**>(&graph))), "create event graph");
        require(SUCCEEDED(graph->QueryInterface(IID_IMediaEvent, reinterpret_cast<void**>(&events))),
                "get graph events");
        require(SUCCEEDED(graph->AddFilter(source, L"MMTS test source")), "attach graph event sink");
    }
    ~EventGraph() {
        graph->RemoveFilter(source); events->Release(); graph->Release();
    }
    bool takeError(HRESULT& error) {
        long code; LONG_PTR first, second;
        while (events->GetEvent(&code, &first, &second, 0) == S_OK) {
            events->FreeEventParams(code, first, second);
            if (code == EC_ERRORABORT) { error = static_cast<HRESULT>(first); return true; }
        }
        return false;
    }
};

static void testPlaybackLifecycle(const std::wstring& directory) {
    const std::wstring media = directory + L"\\lifecycle_fixture.mmts";
    makeMap(media);
    {
        HRESULT hr = S_OK; CMmtTlvSplitter filter(nullptr, &hr);
        require(SUCCEEDED(filter.Load(media.c_str(), nullptr)), "initial stopped Load succeeds");
        require(SUCCEEDED(filter.Pause()), "pause source before reload attempt");
        const HANDLE worker = filter.m_hThread;
        require(filter.Load(L"must-not-replace-current-file.mmts", nullptr) == VFW_E_NOT_STOPPED,
                "paused Load is rejected before changing shared state");
        require(filter.m_filename == media && filter.m_hThread == worker,
                "rejected paused Load preserves file and worker");
        require(SUCCEEDED(filter.Run(0)), "run source before reload attempt");
        require(filter.Load(media.c_str(), nullptr) == VFW_E_NOT_STOPPED,
                "running Load is rejected");
        require(SUCCEEDED(filter.Stop()), "stop source after rejected reload");
        require(SUCCEEDED(filter.Load(media.c_str(), nullptr)), "stopped disconnected reload succeeds");
    }
    {
        Fixture fixture; auto& filter = *fixture.filter;
        filter.m_filename = media;
        const auto pins = filter.m_pins;
        require(filter.Load(L"must-not-replace-current-file.mmts", nullptr) == VFW_E_ALREADY_CONNECTED,
                "connected stopped Load is rejected before opening a new file");
        require(filter.m_pins == pins && filter.m_filename == media,
                "rejected connected Load preserves pins and filename");
        fixture.feed(0, 0, true); fixture.count(1);
    }
    {
        Fixture fixture; auto& filter = *fixture.filter;
        filter.m_filename = media;
        require(SUCCEEDED(filter.Pause()), "start normal-speed segment");
        require(waitFor([&] { return fixture.sink->pin->segments.load() != 0; }), "receive initial segment");
        require(filter.SetRate(2.0) == E_NOTIMPL && filter.SetRate(0.5) == E_NOTIMPL,
                "unsupported speeds are not acknowledged");
        for (double rate : {0.0, -1.0, std::numeric_limits<double>::infinity(),
                            std::numeric_limits<double>::quiet_NaN()})
            require(filter.SetRate(rate) == E_INVALIDARG, "invalid speeds are rejected");
        double rate = 0;
        require(filter.SetRate(1.0) == S_OK && filter.GetRate(&rate) == S_OK && rate == 1.0,
                "reported speed remains normal after rejected changes");
        require(fixture.sink->pin->segmentRate == 1.0, "downstream and reported speeds agree");
    }
    for (HRESULT rejection : {VFW_E_WRONG_STATE, S_FALSE}) {
        Fixture fixture; EventGraph graph(fixture.filter);
        fixture.sink->pin->receiveResult = rejection;
        fixture.feed(0, 0, true);
        require(waitFor([&] { return fixture.sink->pin->receiveCalls.load() == 1; }),
                "downstream rejects first queued sample");
        fixture.sink->pin->receiveResult = S_OK;
        fixture.feed(1, 1, true); fixture.count(1);
        fixture.video->DeliverEOS();
        require(waitFor([&] { return fixture.sink->pin->ends.load() == 1; }),
                "EOS follows recovery from a transient rejection");
        HRESULT error = S_OK;
        require(!graph.takeError(error), "transient rejection does not abort graph");
    }
    {
        Fixture fixture; EventGraph graph(fixture.filter);
        fixture.sink->pin->receiveResult = E_FAIL;
        fixture.feed(0, 0, true);
        fixture.video->DeliverEOS();
        HRESULT error = S_OK;
        require(waitFor([&] { return graph.takeError(error); }) && error == E_FAIL,
                "terminal failure on final video sample aborts graph with original error");
    }
    {
        Fixture fixture; EventGraph graph(fixture.filter);
        fixture.audioSink->pin->failReceive = true;
        const uint8_t frame[] = {0xFF, 0xF1, 0x4C, 0x80, 0x00, 0x1F, 0xFC};
        fixture.audio->DeliverSample(true, 0, 0, true, true, frame, sizeof(frame));
        require(waitFor([&] { return fixture.audioSink->pin->receiveCalls.load() == 1; }),
                "unused audio branch rejects a queued sample");
        require(waitFor([&] {
            return fixture.audio->DeliverSample(true, 0, 0, true, true, frame, sizeof(frame)) == E_FAIL;
        }), "audio rejection reaches producer after the result policy runs");
        HRESULT error = S_OK;
        require(!graph.takeError(error), "an unused audio branch does not abort graph");
    }
}
// A superimpose is an overlay over the running captions, not an alternative to
// them, but a text subtitle track is exclusive downstream. These lock in that
// its cues reach the caption pin rather than a track of their own.
static void testSuperimposeRouting() {
    require(IsCaptionComponentTag(0x30) && IsCaptionComponentTag(0x37),
            "0x30-0x37 is the caption range");
    require(!IsCaptionComponentTag(0x2F) && !IsCaptionComponentTag(0x38),
            "the caption range stops at 0x37");
    require(IsSuperimposeComponentTag(0x38) && IsSuperimposeComponentTag(0x3F),
            "0x38-0x3F is the superimpose range");
    require(!IsSuperimposeComponentTag(0x37) && !IsSuperimposeComponentTag(0x40),
            "the superimpose range is 0x38-0x3F only");

    // Merged: the superimpose cue lands on the caption pin and nowhere else.
    require(SubtitleCueMatchesPin(0x38, 3, 0x30, 2, true),
            "a merged superimpose cue goes to the caption pin");
    require(!SubtitleCueMatchesPin(0x38, 3, 0x38, 3, true),
            "a merged superimpose cue does not also go to a superimpose pin");

    // Not merged: the tag identifies the track, both ways.
    require(SubtitleCueMatchesPin(0x38, 3, 0x38, 3, false),
            "an unmerged superimpose cue keeps its own pin");
    require(!SubtitleCueMatchesPin(0x38, 3, 0x30, 2, false),
            "an unmerged superimpose cue stays off the caption pin");
    require(SubtitleCueMatchesPin(0x30, 2, 0x30, 2, false),
            "a caption cue goes to the caption pin");
    require(!SubtitleCueMatchesPin(0x30, 2, 0x38, 3, false),
            "a caption cue never goes to the superimpose pin");

    // Merging never diverts a caption cue, whatever the setting.
    require(SubtitleCueMatchesPin(0x30, 2, 0x30, 2, false) &&
            !SubtitleCueMatchesPin(0x30, 2, 0x38, 3, false),
            "merging leaves caption routing alone");

    // No tag on either side: fall back to the stream index.
    require(SubtitleCueMatchesPin(-1, 5, -1, 5, false),
            "an untagged cue falls back to the stream index");
    require(!SubtitleCueMatchesPin(-1, 5, -1, 6, false),
            "the index fallback still distinguishes streams");
}
// Minimal MPT plus four timestamped HEVC AUD/IDR pairs (1000..1030s).
// These are transport fixtures, not a decodable video recording.
static void writePacket(std::ofstream& file, uint16_t id, uint32_t seq, bool signaling, const std::vector<uint8_t>& payload) {
    MmtTlv::Common::WriteStream body; body.putBe16U(0); body.put8U(0x61);
    body.put8U(0); body.put8U(signaling ? 2 : 0); body.putBe16U(id); body.putBe32U(0); body.putBe32U(seq); body.write(payload);
    MmtTlv::Common::WriteStream tlv; tlv.put8U(0x7f); tlv.put8U(3); tlv.putBe16U(static_cast<uint16_t>(body.getData().size())); tlv.write(body.getData());
    const auto& data=tlv.getData(); file.write(reinterpret_cast<const char*>(data.data()),data.size());
}
static void makeVideoFile(const std::wstring& path) {
    using MmtTlv::Common::WriteStream;
    std::ofstream file(path,std::ios::binary);
    WriteStream desc;
    desc.putBe16U(0x8011); desc.put8U(2); desc.putBe16U(0);
    desc.putBe16U(1); desc.put8U(12); desc.putBe32U(1); desc.putBe64U((2208988800ULL+1000) << 32);
    desc.putBe16U(0x8026); desc.put8U(1+4+2+8+8); desc.put8U(0xFB); desc.putBe32U(1000); desc.putBe16U(10000);
    desc.putBe32U(1); desc.put8U(0); desc.putBe16U(0); desc.put8U(4); for(int i=0;i<4;++i)desc.putBe16U(0);
    WriteStream table;
    table.put8U(0x20); table.put8U(0); table.putBe16U(static_cast<uint16_t>(7+17+desc.getData().size()));
    table.put8U(0); table.put8U(2); table.putBe16U(1); table.putBe16U(0); table.put8U(1);
    table.put8U(0); table.putBe32U(0); table.put8U(0); table.putBe32U(0x68657631);
    table.put8U(0); table.put8U(1); table.put8U(0); table.putBe16U(0x100);
    table.putBe16U(static_cast<uint16_t>(desc.getData().size())); table.write(desc.getData());
    WriteStream signaling; signaling.put8U(0); signaling.put8U(0);
    signaling.putBe16U(0); signaling.put8U(0); signaling.putBe32U(static_cast<uint32_t>(1+table.getData().size()));
    signaling.put8U(0); signaling.write(table.getData()); writePacket(file,0,1,true,signaling.getData());
    uint32_t seq=0;
    for(int i=0;i<4;++i) for(uint8_t header : {uint8_t{0x46},uint8_t{0x26}}) {
        WriteStream raw; raw.putBe32U(3); raw.write({header,1,0x80});
        WriteStream mpu; mpu.putBe16U(static_cast<uint16_t>(6+14+raw.getData().size())); mpu.put8U(0x28);
        mpu.put8U(0); mpu.putBe32U(1); mpu.putBe32U(0); mpu.putBe32U(i+1); mpu.putBe32U(0);
        mpu.put8U(0); mpu.put8U(0); mpu.write(raw.getData()); writePacket(file,0x100,++seq,false,mpu.getData());
    }
}
static void feedAudio(Fixture& fixture, double pts) {
    // Production locks the pin-routing indices after prescan. The synthetic
    // stream has its default index, so retain the fixture's known audio index.
    fixture.filter->m_handler.setAudioStreamListLocked(true);
    MmtTlv::MmtStream stream(0x101); MmtTlv::MfuData mfu{};
    mfu.pts = mfu.dts = static_cast<uint64_t>(pts * 90000);
    mfu.isFirstFragment = mfu.isLastFragment = true;
    mfu.data = {0x56,0xE0,12,0x40,0,0x11,0x90,0,8,0,0x20,0,0,0,0};
    fixture.filter->m_handler.onAudioData(stream, mfu);
}
static void testEditAndSeek(const std::wstring& directory) {
    constexpr REFERENCE_TIME sec=10000000;
    {
        MmtsEdit::Document parsed;
        require(MmtsEdit::Parse(R"({"timeline":[{"sourceEndMs":20000,"sourceStartMs":10000}],"sourceSize":123,"version":1})", parsed) &&
            parsed.timeline.size()==1 && parsed.timeline[0].startMs==10000 && parsed.timeline[0].endMs==20000,
            "edit JSON accepts reordered root and segment keys");
        require(MmtsEdit::Parse("\xef\xbb\xbf{\"version\":1,\"sourceSize\":123,\"timeline\":[]}", parsed),
                "UTF-8 BOM remains accepted");
        require(MmtsEdit::Parse(R"({"version":1,"sourceSize":123,"metadata":{"sourceStartMs":999,"nested":[null,true,false,-1.2e+3,"}\\\""]},"timeline":[{"sourceEndMs":20,"source\u0053tartMs":10}]})", parsed) &&
            parsed.timeline.size()==1 && parsed.timeline[0].startMs==10,
            "JSON structure and escaped ASCII keys are respected");
        for (const char* invalid : {
            R"({"version":1,"sourceSize":123,"timeline":[{"sourceStartMs":1,"sourceEndMs":2},]})",
            R"({"version":1,"sourceSize":123,"timeline":[{"sourceStartMs":1.5,"sourceEndMs":2}]})",
            R"({"version":1,"sourceSize":123,"timeline":[{"sourceStartMs":1,"sourceStartMs":2,"sourceEndMs":3}]})",
            R"({"version":1,"sourceSize":9223372036854775808,"timeline":[]})",
            R"({"version":1,"sourceSize":123,"timeline":[]}) trailing",
            R"({"version":1,"sourceSize":123,"timeline":[{"sourceStartMs":1})",
            R"({"version":1,"sourceSize":123,"timeline":[{"sourceStartMs":1},{"sourceStartMs":2,"sourceEndMs":3}]})",
            R"({"version":1,"sourceSize":123,"timeline":[{}]})"})
            require(!MmtsEdit::Parse(invalid, parsed), "malformed or ambiguous edit JSON is rejected");
        std::string deep=R"({"version":1,"sourceSize":123,"timeline":[],"extra":)";
        deep+=std::string(40,'[')+"0"+std::string(40,']')+"}";
        require(!MmtsEdit::Parse(deep, parsed), "JSON nesting is bounded");
    }
    const std::wstring media=directory+L"\\edit_fixture.mmts", edit=directory+L"\\edit_fixture.mmtsedit";
    makeVideoFile(media);
    std::ifstream input(media,std::ios::binary|std::ios::ate); const auto size=input.tellg(); input.close();
    {
        std::ofstream out(edit);
        out << "{\"version\":1,\"sourceSize\":" << size << ",\"timeline\":[{\"sourceStartMs\":0,\"sourceEndMs\":10000},{\"sourceStartMs\":20000,\"sourceEndMs\":30000}]}";
    }
    {
        HRESULT hr=S_OK; CMmtTlvSplitter filter(nullptr,&hr);
        require(filter.Load(edit.c_str(),nullptr)==S_OK && filter.m_duration==20*sec && filter.m_editSegments.size()==2,
                "public Load applies multi-cut JSON to generated transport");
        require(filter.Load(media.c_str(),nullptr)==S_OK && filter.m_duration==30*sec && filter.m_editSegments.empty() && !filter.m_hasSidecarIndex,
                "reopening original transport clears previous edit and restores full duration");
    }
    {
        std::ofstream out(edit);
        out << "{\"timeline\":[{\"sourceEndMs\":20000,\"sourceStartMs\":10000}],\"version\":1,\"sourceSize\":" << size << "}";
    }
    {
        HRESULT hr=S_OK; CMmtTlvSplitter filter(nullptr,&hr);
        require(filter.Load(edit.c_str(),nullptr)==S_OK && filter.m_duration==10*sec && filter.m_hasSidecarIndex,
                "public Load preserves an edit with reversed JSON key order");
        require(filter.PlaybackStopPosition()==10*sec && filter.m_stopPos==_I64_MAX,
                "single trim supplies an intrinsic stop without player SetPositions");
        filter.m_stopPos=5*sec; require(filter.PlaybackStopPosition()==5*sec,"earlier player stop remains effective");
        filter.m_stopPos=50*sec; require(filter.PlaybackStopPosition()==10*sec,"later player stop cannot extend an edit");
    }
    {
        Fixture f; auto& filter=*f.filter;
        filter.m_firstPts=1000*sec; filter.m_duration=90*sec;
        filter.m_editSegments={{10*sec,20*sec}}; filter.m_virtualStart=10*sec; filter.m_virtualEnd=20*sec; filter.m_hasSidecarIndex=true;
        filter.ApplySidecarIndex(); filter.m_active=true;
        f.feed(1009,1009,true); f.feed(1010,1010,false);
        f.feed(1020.1,1019.9,false); f.feed(1019.98,1019.98,false);
        f.feed(1020.2,1020,false); f.count(4);
        const auto data=f.sink->pin->snapshot();
        require(data[0].preroll && !data[1].preroll && data[1].pts==0,
                "single trim decodes pre-cut video without displaying it");
        require(data[2].preroll && !data[3].preroll && data[3].pts<10*sec && !filter.m_active,
                "single trim keeps reference/B-picture decode order and stops at exclusive end");
        feedAudio(f,1019); feedAudio(f,1020); feedAudio(f,1021);
        require(waitFor([&]{return f.audioSink->pin->snapshot().size()==1;}),"audio outside single-trim end is dropped");
        filter.m_hasSidecarIndex=false;
        require(filter.PlaybackStopPosition()==_I64_MAX,"unedited playback retains physical EOF behavior");
    }
    {
        Fixture f; auto& filter=*f.filter;
        filter.m_firstPts=1000*sec; filter.m_duration=90*sec;
        filter.m_editSegments={{10*sec,101*sec/10}};
        filter.m_virtualStart=10*sec; filter.m_virtualEnd=101*sec/10; filter.m_hasSidecarIndex=true;
        filter.ApplySidecarIndex(); filter.m_active=true;
        f.feed(1010.2,1009.95,true); f.feed(1010.05,1010,false);
        f.feed(1010.3,1010.1,false); f.count(2);
        const auto data=f.sink->pin->snapshot();
        require(data[0].preroll && !data[1].preroll && !filter.m_active,
                "short trim uses known negative normalized DTS for reference pictures");
    }
    {
        Fixture f; auto& filter=*f.filter;
        filter.m_firstPts=1000*sec; filter.m_segmentStart=30*sec;
        filter.m_seekTarget=filter.m_currentPts=30*sec;
        filter.m_waitingForVideoRap=true; f.video->SetWaitForVideoRap(true);
        f.feed(1029,1029,true); f.count(1);
        require(f.sink->pin->snapshot()[0].preroll && filter.m_currentPts==30*sec,
                "pre-target RAP is preroll and cannot rewind reported seek position");
        feedAudio(f,1029.5); feedAudio(f,1030);
        require(waitFor([&]{return f.audioSink->pin->snapshot().size()==1;}),"pre-target audio is dropped");
        require(f.audioSink->pin->snapshot()[0].pts==0,"first in-range audio starts at segment zero");
        f.feed(1029.5,1029.5,false); f.feed(1030,1030,false); f.count(3);
        const auto data=f.sink->pin->snapshot();
        require(data[1].preroll && !data[2].preroll && data[2].pts==0 && filter.m_currentPts==30*sec,
                "ordinary seek presents only frames at or after the requested time");
    }
    {
        HRESULT hr=S_OK; CMmtTlvSplitter filter(nullptr,&hr);
        filter.m_duration=100*sec; filter.m_currentPts=10*sec;
        LONGLONG stop=-5*sec;
        require(filter.SetPositions(nullptr,AM_SEEKING_NoPositioning,&stop,AM_SEEKING_RelativePositioning)==S_OK && stop==95*sec,
                "relative stop uses reported duration when no explicit stop exists");
        stop=-5*sec; filter.SetPositions(nullptr,AM_SEEKING_NoPositioning,&stop,AM_SEEKING_RelativePositioning);
        require(stop==90*sec,"relative stop uses previous explicit stop");
        LONGLONG start=20*sec; stop=5*sec;
        filter.SetPositions(&start,AM_SEEKING_AbsolutePositioning,&stop,AM_SEEKING_IncrementalPositioning);
        require(start==20*sec && stop==25*sec,"incremental stop uses simultaneously supplied absolute start");
        start=10*sec; stop=5*sec;
        filter.SetPositions(&start,AM_SEEKING_RelativePositioning,&stop,AM_SEEKING_IncrementalPositioning);
        require(start==30*sec && stop==35*sec,"incremental stop follows a relative start");
        start=LLONG_MAX; stop=5*sec;
        filter.SetPositions(&start,AM_SEEKING_RelativePositioning,&stop,AM_SEEKING_IncrementalPositioning);
        require(start==100*sec && stop==100*sec,"overflow and duration clamping precede incremental stop calculation");
    }
}
template<class T> struct ReviewDescriptor : T {
    ReviewDescriptor() : T() { this->descriptorTag=T::kDescriptorTag; this->descriptorLength=0; }
};
static void trackAsset(MmtTlv::Mpt& m, uint32_t type, uint16_t pid, int tag, int mode=3) {
    MmtTlv::Mpt::Asset asset{}; asset.assetType=type;
    MmtTlv::MmtGeneralLocationInfo location{}; location.locationType=0; location.packetId=pid;
    asset.locationInfos.push_back(location);
    auto id=std::make_unique<ReviewDescriptor<MmtTlv::MhStreamIdentificationDescriptor>>(); id->componentTag=tag;
    asset.descriptors.list.push_back(std::move(id));
    if(type==MmtTlv::AssetType::mp4a) {
        auto desc=std::make_unique<ReviewDescriptor<MmtTlv::MhAudioComponentDescriptor>>();
        desc->componentTag=tag; desc->componentType=mode; desc->samplingRate=7;
        asset.descriptors.list.push_back(std::move(desc));
    } else if(type==MmtTlv::AssetType::hev1) {
        auto desc=std::make_unique<ReviewDescriptor<MmtTlv::VideoComponentDescriptor>>();
        desc->componentTag=tag; desc->videoResolution=mode; desc->videoFrameRate=9; desc->videoAspectRatio=3;
        asset.descriptors.list.push_back(std::move(desc));
    }
    m.assets.push_back(std::move(asset));
}
static void publishMpt(Fixture& f, const MmtTlv::Mpt& mpt) {
    using MmtTlv::Common::WriteStream;
    WriteStream body; body.put8U(0); body.put8U(static_cast<uint8_t>(mpt.mmtPackageIdByte.size())); body.write(mpt.mmtPackageIdByte);
    body.putBe16U(0); body.put8U(static_cast<uint8_t>(mpt.assets.size()));
    for(const auto& asset:mpt.assets) {
        WriteStream desc;
        for(const auto& d:asset.descriptors.list) {
            desc.putBe16U(d->getDescriptorTag());
            if(d->getDescriptorTag()==0x8011) {
                auto* value=static_cast<const MmtTlv::MhStreamIdentificationDescriptor*>(d.get());
                desc.put8U(2); desc.putBe16U(value->componentTag);
            } else if(d->getDescriptorTag()==0x8014) {
                auto* value=static_cast<const MmtTlv::MhAudioComponentDescriptor*>(d.get());
                desc.put8U(10); desc.put8U(2); desc.put8U(value->componentType); desc.putBe16U(value->componentTag);
                desc.put8U(0x11); desc.put8U(0); desc.put8U(0x0E); desc.write({0x6A,0x70,0x6E});
            } else {
                auto* value=static_cast<const MmtTlv::VideoComponentDescriptor*>(d.get());
                desc.put8U(8); desc.put8U((value->videoResolution<<4)|value->videoAspectRatio); desc.put8U(value->videoFrameRate);
                desc.putBe16U(value->componentTag); desc.put8U(0); desc.write({0x6A,0x70,0x6E});
            }
        }
        body.put8U(0); body.putBe32U(0); body.put8U(0); body.putBe32U(asset.assetType);
        body.put8U(0); body.put8U(1); body.put8U(0); body.putBe16U(asset.locationInfos[0].packetId);
        body.putBe16U(static_cast<uint16_t>(desc.getData().size())); body.write(desc.getData());
    }
    WriteStream table; table.put8U(0x20); table.put8U(0); table.putBe16U(static_cast<uint16_t>(body.getData().size())); table.write(body.getData());
    WriteStream pa; pa.put8U(0); pa.put8U(0); pa.putBe16U(0); pa.put8U(0); pa.putBe32U(static_cast<uint32_t>(1+table.getData().size())); pa.put8U(0); pa.write(table.getData());
    static uint32_t sequence=0;
    WriteStream packet; packet.putBe16U(0); packet.put8U(0x61); packet.put8U(0); packet.put8U(2); packet.putBe16U(0);
    packet.putBe32U(0); packet.putBe32U(++sequence); packet.write(pa.getData());
    WriteStream tlv; tlv.put8U(0x7F); tlv.put8U(3); tlv.putBe16U(static_cast<uint16_t>(packet.getData().size())); tlv.write(packet.getData());
    MmtTlv::Common::ReadStream input(tlv.getData()); require(f.filter->m_demuxer.demux(input)==MmtTlv::DemuxStatus::Ok,"wire MPT parses");
}
static void initialTracks(Fixture& f) {
    MmtTlv::Mpt initial{}; initial.mmtPackageIdByte={0,1};
    trackAsset(initial,MmtTlv::AssetType::hev1,0x100,0,6);
    trackAsset(initial,MmtTlv::AssetType::mp4a,0x101,0x10);
    trackAsset(initial,MmtTlv::AssetType::hev1,0x102,1,5);
    trackAsset(initial,MmtTlv::AssetType::mp4a,0x103,0x11);
    f.filter->m_handler.setAudioStreamListLocked(true);
    f.filter->m_handler.setRequireAdtsConvertibleAudio(true);
    publishMpt(f,initial);
}
static void audioPacket(Fixture& f, uint16_t pid) {
    const auto* stream=f.filter->m_demuxer.getStream(pid); require(stream!=nullptr,"core registered audio stream");
    MmtTlv::MfuData mfu{}; mfu.pts=mfu.dts=90000; mfu.isFirstFragment=mfu.isLastFragment=true;
    mfu.data={0x56,0xE0,12,0x40,0,0x11,0x90,0,8,0,0x20,0,0,0,0};
    // The LATM case checks routing with an incomplete frame, not codec sound.
    if (stream->is22_2chAudio()) mfu.data.resize(3);
    f.filter->m_handler.onAudioData(*stream,mfu);
}

static void switchService(Fixture& f, uint16_t service) {
    MmtTlv::Plt plt{}; MmtTlv::Plt::Entry entry{};
    entry.mmtPackageIdByte={0,static_cast<uint8_t>(service)}; entry.locationInfos.locationType=0;
    plt.entries.push_back(std::move(entry)); f.filter->m_handler.onPlt(plt);
}
static void videoPacket(Fixture& f, uint16_t pid, double pts, bool rap, bool first=true, bool last=true) {
    const auto* stream=f.filter->m_demuxer.getStream(pid); require(stream!=nullptr,"registered video asset");
    MmtTlv::MfuData mfu{}; mfu.pts=mfu.dts=static_cast<uint64_t>(pts*90000);
    mfu.isFirstFragment=first; mfu.isLastFragment=last;
    mfu.data={0,0,1,static_cast<uint8_t>(rap?0x26:0x02),1,0x80};
    f.filter->m_handler.onVideoData(*stream,mfu);
}
// A RAP whose access unit carries VPS/SPS/PPS, the way a new asset announces
// its configuration in band. The payloads are headers only, not a coded frame.
static void videoParamSetPacket(Fixture& f, uint16_t pid, double pts) {
    const auto* stream=f.filter->m_demuxer.getStream(pid); require(stream!=nullptr,"registered video asset");
    MmtTlv::MfuData mfu{}; mfu.pts=mfu.dts=static_cast<uint64_t>(pts*90000);
    mfu.isFirstFragment=mfu.isLastFragment=true;
    mfu.data={0,0,1,0x40,1,0x80, 0,0,1,0x42,1,0x80, 0,0,1,0x44,1,0x80, 0,0,1,0x26,1,0x80};
    f.filter->m_handler.onVideoData(*stream,mfu);
}
struct SubtitleBranch {
    CaptureFilter* sink;
    CMmtTlvOutputPin* pin;
    explicit SubtitleBranch(Fixture& f) {
        HRESULT hr=S_OK; sink=new CaptureFilter(&hr); sink->NonDelegatingAddRef();
        pin=new CMmtTlvOutputPin(MmtTlvPinKind::Subtitle,&hr,f.filter,&f.filter->m_pinLock,L"Caption",4);
        pin->SetSubtitleComponentTag(0x30); f.filter->m_pins.push_back(pin);
        require(SUCCEEDED(pin->Connect(sink->pin,nullptr)) && SUCCEEDED(pin->Active()),"connect subtitle branch");
    }
    ~SubtitleBranch() {
        pin->DeliverBeginFlush(); pin->DeliverEndFlush(); pin->Inactive();
        pin->Disconnect(); sink->pin->Disconnect(); sink->NonDelegatingRelease();
    }
};
static void queueCaption(Fixture& f, uint16_t pid) {
    const auto streams=f.filter->m_handler.getSubtitleStreams();
    const auto found=std::find_if(streams.begin(),streams.end(),[&](const auto& s){return s.packetId==pid;});
    require(found!=streams.end(),"caption belongs to declared asset");
    CMmtTlvSplitter::ScheduledSubtitleSample cue{}; cue.info=*found;
    cue.start=10000000; cue.stop=20000000; cue.assText="scheduled-caption";
    f.filter->m_scheduledSubtitleSamples.push_back(std::move(cue));
}
static void testTrackTransitions() {
    {
        Fixture f; initialTracks(f);
        MmtTlv::Mpt changed{}; changed.mmtPackageIdByte={0,1};
        trackAsset(changed,MmtTlv::AssetType::hev1,0x100,0,6);
        trackAsset(changed,MmtTlv::AssetType::mp4a,0x150,0x12);
        trackAsset(changed,MmtTlv::AssetType::hev1,0x102,1,5);
        trackAsset(changed,MmtTlv::AssetType::mp4a,0x103,0x11);
        trackAsset(changed,MmtTlv::AssetType::mp4a,0x160,0x10); publishMpt(f,changed);
        require(f.filter->m_demuxer.getStream(0x150)->getStreamIndex()==1,"core recycles removed asset index");
        audioPacket(f,0x150); audioPacket(f,0x160);
        require(waitFor([&]{return f.audioSink->pin->snapshot().size()==1;}),"unknown tag cannot share a known logical audio pin");
        const auto info=f.filter->m_handler.getAudioStream(1);
        require(info && info->packetId==0x160 && info->componentTag==0x10 &&
                f.filter->m_handler.getSelectedAudioStreamIndex()==1,"audio metadata and selection follow tag with stable pin index");
    }
    {
        Fixture f; initialTracks(f); audioPacket(f,0x101);
        require(waitFor([&]{return f.audioSink->pin->snapshot().size()==1;}),"deliver original audio");
        switchService(f,2);
        MmtTlv::Mpt changed{}; changed.mmtPackageIdByte={0,2};
        trackAsset(changed,MmtTlv::AssetType::hev1,0x200,0,6);
        trackAsset(changed,MmtTlv::AssetType::mp4a,0x201,0x10,17); publishMpt(f,changed);
        const auto info=f.filter->m_handler.getAudioStream(1);
        require(info && info->packetId==0x201 && info->latm && info->channels==24,
                "new service updates source format behind the existing audio pin");
        // Transport payload is synthetic: inspect routing/type, not decoded sound.
        audioPacket(f,0x201);
        CMediaType type; require(f.audio->GetMediaType(0,&type)==S_OK && *type.Subtype()==MEDIASUBTYPE_PCM &&
            !f.filter->m_latmPcmDecoders.empty(),"later 22.2ch input selects PCM decoding instead of old AAC passthrough");
        const uint8_t pcm[4]={};
        require(SUCCEEDED(f.audio->DeliverSample(true,20000000,20000000,true,true,pcm,sizeof(pcm))),"deliver PCM with changed type");
        require(waitFor([&]{return f.audioSink->pin->snapshot().size()>=2;}),"new output type reaches downstream");
        const auto data=f.audioSink->pin->snapshot();
        require(data.back().channels==2 && data.back().discontinuity,"source replacement marks PCM type/discontinuity");
        const auto oldDecoder=reinterpret_cast<uintptr_t>(f.filter->m_latmPcmDecoders.front().get());
        switchService(f,3);
        MmtTlv::Mpt next{}; next.mmtPackageIdByte={0,3};
        trackAsset(next,MmtTlv::AssetType::hev1,0x300,0,6);
        trackAsset(next,MmtTlv::AssetType::mp4a,0x301,0x10,17); publishMpt(f,next);
        audioPacket(f,0x301);
        require(f.filter->m_latmPcmDecoders.size()==1 &&
                reinterpret_cast<uintptr_t>(f.filter->m_latmPcmDecoders.front().get())!=oldDecoder,
                "replaced PCM source receives a fresh decoder instead of old partial/config state");
    }
    {
        Fixture f; f.audioSink->pin->rejectTypeChanges=true; f.audio->SetPcmAudioInfo(48000,2,16);
        const uint8_t pcm[4]={};
        require(f.audio->DeliverSample(true,0,0,true,true,pcm,sizeof(pcm))==VFW_E_TYPE_NOT_ACCEPTED &&
            !f.audio->AcceptsSamples() && f.audioSink->pin->snapshot().empty(),"rejected container change cannot deliver PCM labeled as AAC");
        f.audioSink->pin->rejectTypeChanges=false;
        f.audio->DeliverBeginFlush(); f.audio->DeliverEndFlush();
        require(SUCCEEDED(f.audio->DeliverSample(true,0,0,true,true,pcm,sizeof(pcm))),"flush permits a new type negotiation attempt");
        require(waitFor([&]{return f.audioSink->pin->snapshot().size()==1;}),"accepted type change resumes delivery");
    }
    {
        Fixture f; initialTracks(f);
        f.video->SetHevcExtradata({0,0,1,0x40,1});
        videoPacket(f,0x100,0,true); f.count(1);
        videoPacket(f,0x100,0.5,false,true,false); // leave an old partial AU
        switchService(f,2);
        MmtTlv::Mpt changed{}; changed.mmtPackageIdByte={0,2};
        trackAsset(changed,MmtTlv::AssetType::hev1,0x200,0,5);
        trackAsset(changed,MmtTlv::AssetType::mp4a,0x201,0x10); publishMpt(f,changed);
        videoPacket(f,0x200,1,false,false,true);
        videoPacket(f,0x200,2,true); f.count(2);
        const auto data=f.sink->pin->snapshot();
        require(data.back().pts==20000000 && data.back().discontinuity && data.back().width==1920 && data.back().height==1080,
                "automatic switch drops non-RAP, marks discontinuity, updates dimensions and preserves timeline");
        CMediaType type; f.video->GetMediaType(0,&type);
        require(type.FormatLength()==sizeof(VIDEOINFOHEADER2),"old asset HEVC extradata is removed");
        publishMpt(f,changed); videoPacket(f,0x200,3,false); f.count(3);
        require(!f.sink->pin->snapshot().back().discontinuity,"unchanged periodic MPT does not reset the decoder");
        MmtTlv::Mpt reused{}; reused.mmtPackageIdByte={0,2};
        trackAsset(reused,MmtTlv::AssetType::hev1,0x200,1,5); publishMpt(f,reused);
        videoPacket(f,0x200,4,false); videoPacket(f,0x200,5,true); f.count(4);
        require(f.sink->pin->snapshot().back().discontinuity &&
                f.filter->m_handler.isSelectedVideoStream(0),"reused video packet with changed tag resets RAP and selection metadata");
        videoParamSetPacket(f,0x200,6); f.count(5);
        CMediaType rebuilt; f.video->GetMediaType(0,&rebuilt);
        require(rebuilt.FormatLength()>sizeof(VIDEOINFOHEADER2),
                "the new asset's in-band parameter sets restore the announced extradata");
        f.sink->pin->rejectTypeChanges=true;
        f.video->SetVideoInfo(1280,720);
        videoParamSetPacket(f,0x200,7); f.count(6);
        require(f.sink->pin->snapshot().back().width==0,
                "a refused video type change delivers the sample without attaching the new type");
    }
    {
        Fixture f; initialTracks(f); SubtitleBranch captions(f);
        MmtTlv::Mpt old{}; old.mmtPackageIdByte={0,1};
        trackAsset(old,MmtTlv::AssetType::hev1,0x100,0,6);
        trackAsset(old,MmtTlv::AssetType::stpp,0x104,0x30);
        trackAsset(old,MmtTlv::AssetType::stpp,0x105,0x38); publishMpt(f,old);
        queueCaption(f,0x104); queueCaption(f,0x105); publishMpt(f,old);
        require(f.filter->m_scheduledSubtitleSamples.size()==2,"unchanged MPT retains both scheduled caption assets");
        old.assets.pop_back(); publishMpt(f,old);
        require(f.filter->m_scheduledSubtitleSamples.size()==1 && f.filter->m_scheduledSubtitleSamples[0].info.packetId==0x104,
                "asset removal invalidates only its scheduled captions");
        switchService(f,2);
        require(f.filter->m_scheduledSubtitleSamples.empty(),"PLT service change invalidates old scheduled captions");
        MmtTlv::Mpt next{}; next.mmtPackageIdByte={0,2};
        trackAsset(next,MmtTlv::AssetType::hev1,0x200,0,6);
        trackAsset(next,MmtTlv::AssetType::stpp,0x202,0x30); publishMpt(f,next);
        queueCaption(f,0x202); f.filter->PumpScheduledSubtitleSamples(10000000);
        require(waitFor([&]{return captions.sink->pin->snapshot().size()==1;}),"only new-service caption reaches the reused subtitle pin");
    }
}
int wmain(int argc, wchar_t** argv) {
    if (argc != 2) { std::cerr << "Pass the fixture output directory\n"; return 2; }
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    try {
        require(SUCCEEDED(com), "COM startup");
        testPlaybackLifecycle(argv[1]);
        testEditAndSeek(argv[1]);
        testTrackTransitions();
        constexpr REFERENCE_TIME sec = 10000000;
        {
            // A 4:3/50fps service must carry its attributes through connection
            // negotiation and real queued IMediaSample delivery.
            HRESULT hr=S_OK; CMmtTlvSplitter metadata(nullptr,&hr);
            CFilterDemuxerHandler::VideoStreamInfo info{0,0x100,0,1440,1080,true,50,1,4,3};
            metadata.m_videoWidth=1440; metadata.m_videoHeight=1080;
            metadata.m_handler.setKnownVideoStreams({info}); metadata.CreatePins(); CMediaType mt;
            require(SUCCEEDED(metadata.m_pins[0]->GetMediaType(0,&mt)),"get descriptor-based video format");
            const auto* format=reinterpret_cast<const VIDEOINFOHEADER2*>(mt.Format());
            require(format->AvgTimePerFrame==200000 && format->dwPictAspectRatioX==4 && format->dwPictAspectRatioY==3,
                    "initial connection must advertise 50fps and 4:3");
            Fixture fixture; fixture.filter->m_firstPts=0; fixture.filter->m_videoWidth=1440; fixture.filter->m_videoHeight=1080;
            fixture.filter->m_handler.setKnownVideoStreams({info}); fixture.feed(0,0,true); fixture.feed(.02,.02,false); fixture.count(2);
            auto delivered=fixture.sink->pin->snapshot();
            require(delivered[1].pts-delivered[0].pts==200000 && delivered[0].stop-delivered[0].pts==200000 &&
                    delivered[1].stop-delivered[1].pts==200000,"50fps sample duration must agree with PTS spacing");
            require(delivered[0].framePeriod==200000 && delivered[0].aspectX==4 && delivered[0].aspectY==3,
                    "connected pin must notify changed attributes on the sample");
            info.frameRateNumerator=60000; info.frameRateDenominator=1001; info.aspectX=16; info.aspectY=9;
            fixture.filter->m_handler.setKnownVideoStreams({info}); fixture.feed(.04,.04,false); fixture.count(3);
            delivered=fixture.sink->pin->snapshot();
            require(delivered[2].stop-delivered[2].pts==166833 && delivered[2].framePeriod==166833 &&
                    delivered[2].aspectX==16 && delivered[2].aspectY==9,"59.94fps/16:9 update must reach downstream");
            info.frameRateNumerator=24000; fixture.filter->m_handler.setKnownVideoStreams({info});
            fixture.feed(.08,.08,false); fixture.count(4); delivered=fixture.sink->pin->snapshot();
            require(delivered[3].stop-delivered[3].pts==417083,"23.976fps must retain the /1001 denominator");
        }
        {
            HRESULT hr = S_OK; CMmtTlvSplitter filter(nullptr, &hr);
            filter.m_filename = std::wstring(argv[1]) + L"\\playback_fixture.mmts";
            makeMap(filter.m_filename); filter.m_fileSize = 100000;
            filter.LoadSidecarMap(); filter.m_origFirstPts = filter.m_firstPts = 1000 * sec;
            filter.m_editSegments = {{10 * sec, 40 * sec}, {50 * sec, 80 * sec}};
            filter.m_duration = 60 * sec; filter.m_sourceDuration = 90 * sec;
            filter.m_seekTarget = 20 * sec; filter.m_isSeeking = true;
            filter.DemuxLoop();
            require(filter.m_demuxByteOffset == 31000, "EDL startup seeks the normalized 30s RAP");
            filter.m_seekTarget = 35 * sec; filter.DemuxLoop();
            require(filter.m_demuxByteOffset == 31000 && filter.m_curSegment == 1,
                    "seek inside second segment queries source-relative 55s");
            filter.m_editSegments.clear(); filter.m_virtualStart = 10 * sec;
            filter.m_seekTarget = 20 * sec; filter.DemuxLoop();
            require(filter.m_demuxByteOffset == 31000, "single trim retains source-relative lookup");
        }
        {
            Fixture fixture; auto& filter = *fixture.filter;
            filter.m_origFirstPts = filter.m_firstPts = 1000 * sec;
            filter.m_editSegments = {{10 * sec, 40 * sec}, {50 * sec, 80 * sec}};
            filter.m_curSegment = 0; filter.m_curSegmentBase = 0;
            filter.m_waitingForVideoRap = true; fixture.video->SetWaitForVideoRap(true);
            fixture.feed(1009, 1008, true); fixture.feed(1010, 1009, false); fixture.count(2);
            auto captured = fixture.sink->pin->snapshot();
            require(captured[0].preroll && !captured[1].preroll && captured[1].pts == 0,
                    "pre-cut RAP decoded, exact cut frame displayed");
            require(filter.m_currentPts == 0, "pre-cut RAP cannot advance playback position");
            REFERENCE_TIME mapped;
            require(!filter.EditMapPts(1040 * sec, mapped) && filter.m_pendingSegmentJump == -1,
                    "leading audio cannot request a jump");
            fixture.feed(1040.1, 1039.8, false); fixture.feed(1039.9, 1039.9, false); fixture.count(4);
            captured = fixture.sink->pin->snapshot();
            require(captured[2].preroll && !captured[3].preroll,
                    "post-cut reference decoded before in-range B frame");
            require(filter.m_pendingSegmentJump == -1, "reference PTS cannot request a jump");
            fixture.feed(1040.2, 1040, false);
            require(filter.m_pendingSegmentJump == 1, "video DTS requests the next segment at the cut");
            filter.m_pendingSegmentJump = -1; filter.m_curSegment = 1; filter.m_curSegmentBase = 30 * sec;
            filter.m_waitingForVideoRap = true; fixture.video->ResetForSeek();
            fixture.feed(1049, 1048, true); fixture.feed(1050, 1049, false); fixture.count(6);
            captured = fixture.sink->pin->snapshot();
            require(captured[4].preroll && captured[4].discontinuity, "next segment starts with decoder preroll/discontinuity");
            require(!captured[5].preroll && captured[5].pts == 30 * sec && filter.GetSegmentTimeOffset() == 0,
                    "second segment preserves cumulative 30s output time");
            filter.m_segmentStart = 35 * sec;
            bool preroll;
            require(filter.EditMapPts(1054 * sec, mapped, true, &preroll, 1053 * sec) && preroll,
                    "RAP before seek target within a segment is preroll");
            require(!filter.EditMapPts(1054 * sec, mapped), "audio before seek target is not displayed at zero");
            require(filter.EditMapPts(1055 * sec, mapped) && mapped == 35 * sec,
                    "audio at requested seek target retains its program time");
            require(filter.EditMapPts(1079 * sec, mapped, true, &preroll, 1078 * sec) && !preroll,
                    "video before final decode boundary remains playable");
            require(!filter.EditMapPts(1080 * sec, mapped, true, &preroll, 1080 * sec) && filter.m_pendingSegmentJump == -2,
                    "final video boundary requests EOS");
            filter.m_editSegments.clear(); filter.m_waitingForVideoRap = true;
            filter.NotifyVideoRap(sec);
            require(filter.GetSegmentTimeOffset() == sec, "ordinary playback RAP recovery unchanged");
        }
        {
            Fixture fixture; auto& filter = *fixture.filter;
            WorkerState worker{filter.m_hStop};
            filter.m_active = true;
            filter.m_hThread = CreateThread(nullptr, 0, waitingWorker, &worker, 0, nullptr);
            require(filter.m_hThread != nullptr, "start track-change worker fixture");
            require(filter.Enable(1, AMSTREAMSELECTENABLE_ENABLE) == S_OK, "change selected video");
            require(worker.exited && filter.m_hThread == nullptr && filter.m_handler.getSelectedVideoStreamIndex() == 2,
                    "track selection joins producer before resetting pins");
            require(fixture.audioSink->pin->begins != 0, "video selection flushes connected audio too");
            const unsigned flushedVideo = fixture.sink->pin->begins;
            worker.exited = false; filter.m_active = true;
            filter.m_hThread = CreateThread(nullptr, 0, waitingWorker, &worker, 0, nullptr);
            require(filter.Enable(3, AMSTREAMSELECTENABLE_ENABLE) == S_OK, "change selected audio");
            require(worker.exited && filter.m_hThread == nullptr && filter.m_handler.getSelectedAudioStreamIndex() == 3,
                    "audio selection joins producer before resetting pins");
            require(fixture.sink->pin->begins > flushedVideo, "audio selection flushes connected video too");
            require(filter.Enable(99, AMSTREAMSELECTENABLE_ENABLE) == E_INVALIDARG, "invalid selection rejected");
        }
        {
            // A connected audio pin whose downstream rejects every sample must
            // stop producing, so the 22.2ch LATM decode never runs for it.
            Fixture fixture;
            IMemAllocator* audioAllocator = nullptr;
            ALLOCATOR_PROPERTIES audioProps{};
            require(SUCCEEDED(fixture.audioSink->pin->GetAllocator(&audioAllocator)),
                    "get the negotiated audio allocator");
            const HRESULT propsHr = audioAllocator->GetProperties(&audioProps);
            audioAllocator->Release();
            require(SUCCEEDED(propsHr), "read the audio allocator properties");
            // 64 AAC frames, about 1.4s. Deliberately not deeper: a downstream
            // decoder that holds its filter lock across Deliver() holds it for
            // as long as this lead, and a deeper queue bought nothing when it
            // was measured.
            require(audioProps.cBuffers == 64, "audio pin keeps its 1.4s of lead");
            // A channel boundary can change an asset's format under a connected
            // pin. The new media type must reach the next sample.
            const uint8_t adts[] = {0xFF, 0xF1, 0x4C, 0x80, 0x00, 0x1F, 0xFC};
            fixture.audio->DeliverSample(true, 0, 0, true, true, adts, sizeof(adts));
            require(waitFor([&] { return fixture.audioSink->pin->snapshot().size() == 1; }),
                    "first audio sample delivered");
            require(fixture.audioSink->pin->snapshot()[0].channels == 0,
                    "an unchanged format attaches no media type");
            fixture.audio->SetAudioInfo(48000, 6);
            fixture.audio->DeliverSample(true, 213333, 213333, true, true, adts, sizeof(adts));
            require(waitFor([&] { return fixture.audioSink->pin->snapshot().size() == 2; }),
                    "second audio sample delivered");
            require(fixture.audioSink->pin->snapshot()[1].channels == 6,
                    "the changed channel count reaches the decoder");
            fixture.audio->SetAudioInfo(48000, 6);
            fixture.audio->DeliverSample(true, 426666, 426666, true, true, adts, sizeof(adts));
            require(waitFor([&] { return fixture.audioSink->pin->snapshot().size() == 3; }),
                    "third audio sample delivered");
            require(fixture.audioSink->pin->snapshot()[2].channels == 0,
                    "setting the same format again attaches nothing");

            fixture.audioSink->pin->failReceive = true;
            const uint8_t frame[] = {0xFF, 0xF1, 0x4C, 0x80, 0x00, 0x1F, 0xFC};
            // The queue only reports the failure once its worker has tried the
            // sample, so give it a slot between deliveries to catch up.
            bool suppressed = false;
            for (int i = 0; i < 400 && !suppressed; ++i) {
                fixture.audio->DeliverSample(true, i * 213333LL, i * 213333LL, true, true,
                                             frame, sizeof(frame));
                suppressed = !fixture.audio->AcceptsSamples();
                if (!suppressed) Sleep(1);
            }
            require(suppressed, "audio pin stops producing once its downstream keeps failing");
            require(fixture.audio->DeliverSample(true, 0, 0, true, true, frame, sizeof(frame)) == S_FALSE,
                    "suppressed audio pin takes no further samples");
            require(fixture.video->AcceptsSamples(), "video pin is never suppressed");
            fixture.audioSink->pin->failReceive = false;
            // EndFlush waits for the queue's flush, so it needs its BeginFlush.
            require(SUCCEEDED(fixture.audio->DeliverBeginFlush()), "begin flush the audio branch");
            require(SUCCEEDED(fixture.audio->DeliverEndFlush()), "flush the audio branch");
            require(fixture.audio->AcceptsSamples(), "a flush lets the audio pin try again");
        }
        testSuperimposeRouting();
        CoUninitialize(); std::cout << "Playback state tests passed: " << checks << " checks\n"; return 0;
    } catch (const std::exception& e) {
        if (SUCCEEDED(com)) CoUninitialize(); std::cerr << e.what() << '\n'; return 1;
    }
}
