#include <cstring>
#include <optional>
#include <vector>
// MmtStream keeps its descriptor tables private to MmtTlvDemuxer, and the
// extrapolation test has to plant them. Same idiom as playback_state_test.
#define private public
#include "mmtStream.h"
#undef private
#include "DsHandler.h"
#include "mpt.h"
#include "mhEit.h"
#include "plt.h"
#include "mmtStream.h"
#include "mmtTlvDemuxer.h"
#include "mhStreamIdentificationDescriptor.h"
#include "videoComponentDescriptor.h"
#include "timebase.h"
#include <iostream>
#include <memory>
#include <stdexcept>

static void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
// Directly constructed descriptors still need the tags normally set by unpack().
template<class T> class TestDescriptor : public T {
public:
    TestDescriptor() : T() { this->descriptorTag = T::kDescriptorTag; this->descriptorLength = 0; }
};
class PresentEvent : public MmtTlv::MhEit {
public:
    PresentEvent(uint16_t service) {
        tableId = MmtTlv::MmtTableId::MhEitPf;
        sectionNumber = 0; serviceId = service;
        auto event = std::make_shared<Event>();
        event->eventId = 1; event->startTime = (60000LL << 24) | 0x120000;
        events.push_back(event);
    }
};
static void testServiceId(const std::vector<uint8_t>& package, uint16_t service) {
    CFilterDemuxerHandler handler;
    MmtTlv::Mpt mpt{}; mpt.mmtPackageIdByte = package; handler.onMpt(mpt);
    unsigned callbacks = 0;
    handler.setProgramStartCallback([&](long long, uint32_t id) {
        require((id >> 16) == service, "event must belong to the package service"); ++callbacks;
    });
    handler.onMhEit(PresentEvent(service));
    require(callbacks == 1, "accept the service in the low 16 bits of package_id");
    handler.onMhEit(PresentEvent(static_cast<uint16_t>(service + 1)));
    require(callbacks == 1, "ignore another service's present event");
}
static void addAsset(MmtTlv::Mpt& m, uint32_t type, uint16_t pid, uint16_t tag) {
    MmtTlv::Mpt::Asset asset{}; asset.assetType = type;
    MmtTlv::MmtGeneralLocationInfo location{}; location.locationType = 0; location.packetId = pid;
    asset.locationInfos.push_back(location);
    auto id = std::make_unique<TestDescriptor<MmtTlv::MhStreamIdentificationDescriptor>>(); id->componentTag = tag;
    asset.descriptors.list.push_back(std::move(id)); m.assets.push_back(std::move(asset));
}
static void fillPackage(MmtTlv::Mpt& m, uint16_t service, uint16_t base) {
    m.mmtPackageIdByte = {0, static_cast<uint8_t>(service)};
    addAsset(m, MmtTlv::AssetType::hev1, base, 0);
    addAsset(m, MmtTlv::AssetType::mp4a, base + 1, 0x10);
    addAsset(m, MmtTlv::AssetType::stpp, base + 2, 0x30);
}
static void announce(CFilterDemuxerHandler& handler, std::initializer_list<uint16_t> services) {
    MmtTlv::Plt plt{};
    for (auto service : services) {
        MmtTlv::Plt::Entry entry{}; entry.mmtPackageIdByte = {0, static_cast<uint8_t>(service)};
        entry.locationInfos.locationType = 0; plt.entries.push_back(std::move(entry));
    }
    handler.onPlt(plt);
}
static void feedVideo(CFilterDemuxerHandler& handler, uint16_t pid) {
    MmtTlv::MmtStream stream(pid); MmtTlv::MfuData mfu{};
    mfu.pts = mfu.dts = 90000; mfu.data = {0,0,1,0x26,1,0x80};
    mfu.isFirstFragment = mfu.isLastFragment = true; handler.onVideoData(stream, mfu);
}
static void testPackages() {
    CFilterDemuxerHandler handler; MmtTlv::Mpt a{}, b{};
    fillPackage(a, 1, 0x100); fillPackage(b, 2, 0x200);
    unsigned video = 0, subtitles = 0, controls = 0, audio = 0, programs = 0;
    handler.setVideoCallback([&](int,bool,long long,long long,bool,bool,const uint8_t*,size_t){++video;});
    handler.setAudioCallback([&](int,bool,long long,long long,bool,bool,const uint8_t*,size_t){++audio;});
    handler.setSubtitleCallback([&](int,uint16_t,int,long long,long long,const uint8_t*,size_t){++subtitles;});
    handler.setSubtitleControlCallback([&](const auto&){++controls;});
    handler.setProgramStartCallback([&](long long,uint32_t){++programs;});
    handler.onMpt(a); const auto firstControls = controls;
    handler.setAudioStreamListLocked(true); handler.onMpt(b);
    require(handler.getVideoStreams().size() == 1 && handler.getVideoStreams()[0].packetId == 0x100,
            "another package must not replace the selected video");
    require(handler.getAudioStreams()[0].packetId == 0x101 && handler.getSubtitleStreams()[0].packetId == 0x102 && controls == firstControls,
            "other-service MPT must not replace audio/subtitles or clear their controls");
    feedVideo(handler,0x200); feedVideo(handler,0x100); require(video == 1,"only selected-service video is delivered");
    for (uint16_t base : {0x100,0x200}) {
        MmtTlv::MmtStream aud(base+1), sub(base+2); MmtTlv::MfuData mfu{};
        mfu.data = {0x56,0xE0,12,0x40,0,0x11,0x90,0,8,0,0x20,0,0,0,0};
        mfu.isFirstFragment = mfu.isLastFragment = true; handler.onAudioData(aud,mfu);
        mfu.data = {'<','t','t','/','>'}; handler.onSubtitleData(sub,mfu);
    }
    require(audio == 1 && subtitles == 1,"other services' audio and captions must not leak to selected pins");
    handler.onMhEit(PresentEvent(2)); handler.onMhEit(PresentEvent(1)); require(programs == 1,"EIT must remain scoped to the selected service");
    handler.reset(); handler.onMpt(b); feedVideo(handler,0x200); require(video == 1,"seek reset must keep service selection");
    announce(handler,{2,1}); handler.onMpt(b); require(handler.getVideoStreams()[0].packetId == 0x100,"PLT order must not change an available selection");
    CFilterDemuxerHandler prescanCopy; prescanCopy.copyServiceSelectionFrom(handler); prescanCopy.onMpt(b);
    require(prescanCopy.getVideoStreams().empty(),"playback must preserve the service chosen by pre-scan");
    announce(handler,{2}); handler.onMpt(b); feedVideo(handler,0x100); feedVideo(handler,0x200);
    require(video == 2 && handler.getVideoStreams()[0].packetId == 0x200,"PLT-confirmed channel change must follow the new service");
    announce(handler,{}); feedVideo(handler,0x200); handler.onMpt(b); require(video == 2,"empty PLT suppresses stale media and MPTs");
    const auto beforeEmptyEvents = programs; handler.onMhEit(PresentEvent(2));
    require(programs == beforeEmptyEvents,"empty PLT must suppress stale EIT as well as media");
    announce(handler,{1}); handler.onMpt(a); feedVideo(handler,0x100); require(video == 3,"new PLT/MPT restores service playback");
    MmtTlv::Mpt empty{}; empty.mmtPackageIdByte = {0,1}; handler.onMpt(empty);
    require(handler.getVideoStreams().empty() && handler.getSubtitleStreams().empty(),"selected-service removal must clear video and caption declarations");
    handler.resetAudioSelection(); handler.onMpt(b); feedVideo(handler,0x200); require(video == 4,"new file must reset service ownership");
}
static void testVideoAttributes() {
    static constexpr uint32_t expected[][2] = {
        {0,1},{15,1},{24000,1001},{24,1},{25,1},{30000,1001},{30,1},
        {50,1},{60000,1001},{60,1},{100,1},{120000,1001},{120,1}
    };
    for (uint8_t code = 1; code <= 12; ++code) {
        CFilterDemuxerHandler handler; MmtTlv::Mpt mpt{}; mpt.mmtPackageIdByte = {0,1};
        addAsset(mpt,MmtTlv::AssetType::hev1,0x100,0);
        auto descriptor = std::make_unique<TestDescriptor<MmtTlv::VideoComponentDescriptor>>();
        descriptor->componentTag=0; descriptor->videoResolution=5; descriptor->videoAspectRatio=1; descriptor->videoFrameRate=code;
        auto* changed=descriptor.get(); mpt.assets.back().descriptors.list.push_back(std::move(descriptor)); handler.onMpt(mpt);
        auto info=handler.getSelectedVideoStream();
        require(info && info->frameRateNumerator==expected[code][0] && info->frameRateDenominator==expected[code][1],"preserve all defined rational video rates");
        require(info->width==1440 && info->height==1080 && info->aspectX==4 && info->aspectY==3,"preserve 4:3 display aspect separately from resolution");
        changed->videoFrameRate=9; changed->videoAspectRatio=3; handler.onMpt(mpt); info=handler.getSelectedVideoStream();
        require(info && info->frameRateNumerator==60 && info->aspectX==16 && info->aspectY==9,"periodic MPT must update video attributes");
    }
}
static void testAudioFormatInPlace() {
    CFilterDemuxerHandler handler; MmtTlv::Mpt mpt{}; mpt.mmtPackageIdByte = {0,1};
    addAsset(mpt,MmtTlv::AssetType::mp4a,0x110,16);
    auto descriptor = std::make_unique<TestDescriptor<MmtTlv::MhAudioComponentDescriptor>>();
    descriptor->componentTag=16; descriptor->samplingRate=0b111; descriptor->componentType=0b01001;
    auto* changed=descriptor.get(); mpt.assets.back().descriptors.list.push_back(std::move(descriptor)); handler.onMpt(mpt);
    auto info=handler.getAudioStream(0);
    require(info && info->channels==6 && info->samplingRate==48000 && !info->latm,"audio component descriptor gives the asset format");
    // A channel boundary swaps what each packet carries. The stream set is
    // locked once pins exist, but the format behind one still has to get out.
    handler.setAudioStreamListLocked(true);
    changed->componentType=0b00011; handler.onMpt(mpt); info=handler.getAudioStream(0);
    require(info && info->channels==2,"a locked audio list still follows a format change in place");
    changed->componentType=0b10001; handler.onMpt(mpt); info=handler.getAudioStream(0);
    require(info && info->latm && info->channels==24,"a locked audio list follows a switch to 22.2ch LATM");
}
static void testAudioLanguage() {
    CFilterDemuxerHandler handler; MmtTlv::Mpt mpt{}; mpt.mmtPackageIdByte = {0,1};
    addAsset(mpt,MmtTlv::AssetType::mp4a,0x110,16);
    auto descriptor = std::make_unique<TestDescriptor<MmtTlv::MhAudioComponentDescriptor>>();
    descriptor->componentTag=16; descriptor->samplingRate=0b111; descriptor->componentType=0b00011;
    std::memcpy(descriptor->language1,"jpn",4);
    auto* audio=descriptor.get(); mpt.assets.back().descriptors.list.push_back(std::move(descriptor));
    require(handler.getAudioLanguage(0x110,16).empty(),"an unseen audio asset has no language");
    handler.onMpt(mpt);
    require(handler.getAudioLanguage(0x110,16)=="jpn","a descriptor without text falls back to its ISO 639 code");
    audio->text="\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E"; handler.onMpt(mpt);
    require(handler.getAudioLanguage(0x110,16)==audio->text,"the broadcaster's text names the language");
    audio->text.clear(); handler.onMpt(mpt);
    require(handler.getAudioLanguage(0x110,16)=="\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E","a later code-only MPT keeps the known text");
    require(handler.getAudioLanguage(0x210,16)=="\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E","another channel's packet under the same tag shares the label");
    handler.setAudioStreamListLocked(true);
    handler.rememberAudioLanguage(0x111,17,"\xE8\x8B\xB1\xE8\xAA\x9E","eng");
    require(handler.getAudioLanguage(0x111,17)=="\xE8\x8B\xB1\xE8\xAA\x9E","a label read outside the demux is kept after the list is locked");
    handler.resetAudioSelection();
    require(handler.getAudioLanguage(0x110,16).empty(),"a new file forgets the old labels");
}
static void feedPackage(MmtTlv::MmtTlvDemuxer& demuxer, uint32_t sequence, bool replace) {
    using MmtTlv::Common::WriteStream;
    WriteStream body; body.put8U(0); body.put8U(2); body.putBe16U(1); body.putBe16U(0); body.put8U(2);
    auto asset = [&](uint32_t type, uint16_t packetId) {
        body.put8U(0); body.putBe32U(0); body.put8U(0); body.putBe32U(type); body.put8U(0); body.put8U(1);
        body.put8U(0); body.putBe16U(packetId); body.putBe16U(5); body.putBe16U(0x8011); body.put8U(2); body.putBe16U(0);
    };
    if (replace) { asset(MmtTlv::AssetType::aapp,0x300); asset(MmtTlv::AssetType::hev1,0x101); }
    else { asset(MmtTlv::AssetType::hev1,0x100); asset(MmtTlv::AssetType::aapp,0x300); }
    WriteStream table; table.put8U(0x20); table.put8U(0); table.putBe16U(static_cast<uint16_t>(body.getData().size())); table.write(body.getData());
    WriteStream pa; pa.put8U(0); pa.put8U(0); pa.putBe16U(0); pa.put8U(0);
    pa.putBe32U(static_cast<uint32_t>(1+table.getData().size())); pa.put8U(0); pa.write(table.getData());
    WriteStream packet; packet.putBe16U(0); packet.put8U(0x61); packet.put8U(0); packet.put8U(2); packet.putBe16U(0);
    packet.putBe32U(0); packet.putBe32U(sequence); packet.write(pa.getData());
    WriteStream tlv; tlv.put8U(0x7F); tlv.put8U(3); tlv.putBe16U(static_cast<uint16_t>(packet.getData().size())); tlv.write(packet.getData());
    MmtTlv::Common::ReadStream input(tlv.getData()); require(demuxer.demux(input)==MmtTlv::DemuxStatus::Ok,"wire MPT must parse");
}
static void testStableCoreIndices() {
    MmtTlv::MmtTlvDemuxer demuxer; CFilterDemuxerHandler handler;
    handler.setDemuxer(demuxer); demuxer.setDemuxerHandler(handler);
    feedPackage(demuxer,1,false); feedPackage(demuxer,2,true);
    const auto* stream=demuxer.getStream(0x101); const auto info=handler.getSelectedVideoStream();
    require(stream && info && info->packetId==0x101 && info->streamIndex==stream->getStreamIndex() && info->streamIndex==0,
            "filter metadata must use stable core indices after MPT reordering and replacement");
}
static void testTimingExtrapolation() {
    // A stream whose descriptors only cover an MPU further on: what the start of
    // a file and the first read after a seek both look like, because the entry
    // for the MPU being decoded went by before any asset was mapped.
    constexpr uint32_t kSeq = 1000;
    constexpr uint32_t kNumOfAu = 4;
    constexpr uint16_t kStep = 3840;        // 21.33 ms at a 180000 timescale
    constexpr uint64_t kAnchorPresentation = 1000000;  // microseconds

    auto makeStream = [](uint32_t anchorSeq, uint16_t step, uint32_t numOfAu) {
        auto stream = std::make_unique<MmtTlv::MmtStream>(0x110);
        stream->timeBase = {1, 180000};
        stream->lastMpuSequenceNumber = kSeq;
        MmtTlv::MpuTimestampDescriptor::Entry ts{};
        ts.mpuSequenceNumber = anchorSeq;
        ts.mpuPresentationTime = kAnchorPresentation;
        stream->mpuTimestamps.push_back(ts);
        MmtTlv::MpuExtendedTimestampDescriptor::Entry ext{};
        ext.mpuSequenceNumber = anchorSeq;
        ext.mpuDecodingTimeOffset = 0;
        ext.numOfAu = static_cast<uint8_t>(numOfAu);
        ext.ptsOffsets.assign(numOfAu, step);
        ext.dtsPtsOffsets.assign(numOfAu, 0);
        stream->mpuExtendedTimestamps.push_back(ext);
        return stream;
    };

    // The anchor sits 4 MPUs ahead, so the AUs being timed are 4 * 4 * kStep
    // earlier, and each one a step after the last.
    const int64_t anchorDts = av_rescale(kAnchorPresentation, 180000, 1000000ll);
    const int64_t expectedFirst = anchorDts - 4 * static_cast<int64_t>(kNumOfAu) * kStep;
    {
        auto stream = makeStream(kSeq + 4, kStep, kNumOfAu);
        for (uint32_t i = 0; i < kNumOfAu; ++i) {
            const auto timing = stream->getNextPtsDts();
            require(timing.second == expectedFirst + static_cast<int64_t>(i) * kStep,
                    "a late timestamp descriptor must place the AU, not drop it");
            require(timing.first == timing.second, "no reorder delay means pts equals dts");
        }
        require(stream->extrapolated == kNumOfAu, "every placed AU must be counted");
        require(stream->droppedNoTimestamp == 0, "a placed AU is not a dropped one");
    }
    // An anchor behind works the same way, walking forwards.
    {
        auto stream = makeStream(kSeq - 2, kStep, kNumOfAu);
        const auto timing = stream->getNextPtsDts();
        require(timing.second == anchorDts + 2 * static_cast<int64_t>(kNumOfAu) * kStep,
                "an earlier MPU's entry must place the AU by walking forwards");
    }
    // The guards. A varying offset means the MPU duration is not predictable,
    // and a distant anchor could have a channel boundary in between, where
    // presentation time restarts and the arithmetic would be confidently wrong.
    {
        auto stream = makeStream(kSeq + 4, kStep, kNumOfAu);
        stream->mpuExtendedTimestamps[0].ptsOffsets[2] = kStep * 2;
        bool threw = false;
        try { stream->getNextPtsDts(); } catch (const std::out_of_range&) { threw = true; }
        require(threw && stream->extrapolationRefusedShape == 1,
                "a varying AU offset must refuse extrapolation");
    }
    {
        auto stream = makeStream(kSeq + 64, kStep, kNumOfAu);
        bool threw = false;
        try { stream->getNextPtsDts(); } catch (const std::out_of_range&) { threw = true; }
        require(threw && stream->extrapolationRefusedDistance == 1,
                "a distant anchor must refuse extrapolation");
    }
    {
        auto stream = std::make_unique<MmtTlv::MmtStream>(0x110);
        stream->timeBase = {1, 180000};
        stream->lastMpuSequenceNumber = kSeq;
        bool threw = false;
        try { stream->getNextPtsDts(); } catch (const std::out_of_range&) { threw = true; }
        require(threw && stream->extrapolationRefusedNoAnchor == 1,
                "no descriptor at all must still drop the AU");
    }
}
int main() {
    try {
        testServiceId({0,2}, 2); testServiceId({1,0,2}, 2);
        testServiceId({0,1,0,2}, 2); testServiceId({1,2,3,4,0x12,0x34}, 0x1234);
        testPackages(); testVideoAttributes(); testAudioFormatInPlace(); testAudioLanguage(); testStableCoreIndices(); testTimingExtrapolation();
        std::cout << "Transport state tests passed: package identity, service isolation, PLT transitions, audio format changes, audio languages, seek selection and timing extrapolation\n"; return 0;
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
