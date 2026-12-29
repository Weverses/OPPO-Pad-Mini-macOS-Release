// SPDX-License-Identifier: BSD-2-Clause-Patent
// Layout vectors follow sqlsec/Snapdragon-Hackintosh eaa3489
// tools/cdsp-npu/ane_system/x1e_aned.mm:2245 (ANEProgramRequestArgs)
// and :2718 (ANEReqCallbackData and FrameDone).
#include <cassert>
#include <cstdio>
#include <cstring>
#include "../tools/tablet/OPDNativeNPU/ane/OpdAneRequest.h"

int main() {
    X1ECdspAneReq wire{};
    wire.selector = 2;
    wire.isAsync = 1;
    wire.structInSz = 3152;
    wire.structOutCap = 64;
    auto put = [&](unsigned at, uint32_t v) { std::memcpy(wire.structIn + at, &v, 4); };
    put(0, 0x11223344);
    put(4, 0x55667788);
    put(8, 0xabcdef01);
    put(12, 0x23456789);
    put(0x1c, 9);
    put(0x20, 1);
    put(0x81c, 2);
    put(0x24, 12);
    put(0x28, 97);
    put(0x2c, 35);
    put(0x424, 1);
    put(0x428, 0);
    opd_ane::Request r{};
    assert(!r.decode(wire));
    assert(r.nin == 1 && r.nout == 2 && r.proc == 9);
    assert(r.inputs[0] == 12 && r.outputs[0] == 35 && r.outputs[1] == 97);

    X1ECdspAneResp out{};
    r.reply(wire, out, true, -1);
    assert(out.structOutSz == 64 && out.sendAsync && !out.asyncStatus && out.asyncRefCnt == 13);
    assert(out.asyncRefs[0] == 0 && out.asyncRefs[1] == 0xabcdef01 && out.asyncRefs[2] == 0x23456789);
    assert(out.asyncRefs[3] == 0x55667788 && out.asyncRefs[4] == 0x11223344 && out.asyncRefs[7] == 4);
    uint64_t callback[8]{};
    std::memcpy(callback, out.structOut, sizeof(callback));
    assert(callback[0] == 0x5566778811223344ULL && callback[1] == 0x23456789abcdef01ULL);
    assert(callback[4] == 0 && callback[5] == 4);

    wire.structOutCap = 0;
    out = {};
    r.reply(wire, out, false, -7);
    assert(!out.kr && out.sendAsync && out.asyncStatus == -7);

    wire.scalarInCnt = wire.scalarIn[0] = 1;
    const unsigned capacities[] = {0, 32, 39, 40, 48};
    for (unsigned cap : capacities) {
        wire.structOutCap = cap;
        out = {};
        r.reply(wire, out, false, -7);
        assert(!out.sendAsync && out.kr == (cap < 40 ? -7 : 0));
        out = {};
        r.reply(wire, out, true, -7);
        assert(!out.sendAsync && !out.kr);
    }
    wire.structOutCap = 48;
    out = {};
    r.reply(wire, out, false, -7);
    assert(!out.sendAsync && !out.asyncRefCnt && out.structOutSz == 48);
    std::memcpy(callback, out.structOut, sizeof(callback));
    assert(callback[4] == 0xfffffff9 && !callback[5]);

    put(0x2c, 97); // two different output symbols share one IOSurface
    assert(opd_ane::Request{}.decode(wire));
    put(0x2c, 12); // output would overwrite the input before CPU verification
    assert(opd_ane::Request{}.decode(wire));
    put(0x2c, 35);
    put(0x428, 1); // duplicate output index
    assert(opd_ane::Request{}.decode(wire));
    put(0x428, 5);
    assert(opd_ane::Request{}.decode(wire));
    put(0x428, 0);
    put(0x24, 0);
    assert(opd_ane::Request{}.decode(wire));
    put(0x24, 12);
    put(0x81c, 255);
    assert(opd_ane::Request{}.decode(wire));
    put(0x81c, UINT32_MAX);
    assert(opd_ane::Request{}.decode(wire));
    put(0x81c, 2);
    wire.structInSz = 0x81f;
    assert(opd_ane::Request{}.decode(wire));

    // VNRecognizeTextRequest on 26C5035r: W384 is procedure 12.
    // Its position tensor (25) precedes the image (24) on the wire.
    wire.structInSz = 3152;
    put(0x1c, 12); put(0x20, 2); put(0x81c, 1);
    put(0x420, 25); put(0x424, 24); put(0x428, 12);
    opd_ane::Request seq{};
    assert(opd_ane::Request{}.decode(wire)); // never reinterpret the XPC ABI
    assert(!seq.decode(wire, opd_ane::SymbolMap::Sequence));
    assert(seq.inputs[0] == 97 && seq.inputs[1] == 12 && seq.outputs[0] == 35);
    put(0x420, 23);
    assert(opd_ane::Request{}.decode(wire, opd_ane::SymbolMap::Sequence));
    put(0x420, 25); put(0x428, 13);
    assert(opd_ane::Request{}.decode(wire, opd_ane::SymbolMap::Sequence));
    put(0x428, 12); put(0x1c, UINT32_MAX);
    assert(opd_ane::Request{}.decode(wire, opd_ane::SymbolMap::Sequence));

    // Observed W384 FP16 input: 128 rows x 768 bytes, plus 64
    // allocation bytes on both input surfaces. No trailer on the output.
    assert(opd_ane::sequenceViews(384, 34, 98368, 1280064, 49152));
    assert(!opd_ane::sequenceViews(448, 34, 98368, 1280064, 49152));
    assert(!opd_ane::sequenceViews(384, 34, 98367, 1280064, 49152));
    assert(!opd_ane::sequenceViews(384, 34, 98368, 1279999, 49152));
    assert(!opd_ane::sequenceViews(384, 34, 98368, 1280064, 49151));
    assert(!opd_ane::sequenceViews(384, 439, 98368, 1280064, 49152));

    put(0x1c, 47); put(0x20, 1); put(0x420, 47); put(0x424, 47);
    assert(!opd_ane::Request{}.decode(wire, opd_ane::SymbolMap::CJ));
    put(0x420, 46);
    assert(opd_ane::Request{}.decode(wire, opd_ane::SymbolMap::CJ));
    put(0x420, 47); put(0x82c, 1);
    assert(opd_ane::Request{}.decode(wire, opd_ane::SymbolMap::CJ));
    assert(opd_ane::cjViews(350, 98304, 147456));
    assert(!opd_ane::cjViews(450, 98304, 147456));
    assert(!opd_ane::cjViews(350, 98304, 135167));

    // Native detector uses local indices but requires a complete, zero-offset packet.
    constexpr auto td = opd_ane::SymbolMap::Detector;
    put(0x1c, 0); put(0x420, 0); put(0x81c, 7); put(0x82c, 0);
    for (unsigned i = 0; i < 7; ++i) {
        put(0x28 + i * 4, 106 - i);
        put(0x424 + i * 4, 6 - i);
    }
    opd_ane::Request frame{};
    assert(!frame.decode(wire, td));
    for (unsigned i = 0; i < 7; ++i) assert(frame.outputs[i] == 100 + i);
    size_t region = 122880, image = 921600;
    auto query = [&](uint32_t sid, size_t &bytes) {
        bytes = sid == 12 ? image : sid == 103 ? region : 276480;
        return true;
    };
    assert(frame.detectorViews(query));
    --image;
    assert(!frame.detectorViews(query));
    ++image;
    --region;
    assert(!frame.detectorViews(query));
    region = 115200; // compact rows cannot represent the published 512-byte stride
    assert(!frame.detectorViews(query));
    put(0x82c, 64);
    assert(opd_ane::Request{}.decode(wire, td));
    assert(!opd_ane::Request{}.decode(wire)); // local XPC contract stays independent
    put(0x82c, 0); put(0x848, 64);
    assert(opd_ane::Request{}.decode(wire, td));
    put(0x848, 0); wire.structInSz = 3151;
    assert(opd_ane::Request{}.decode(wire, td));

    opd_ane::Gate detector, recognition;
    detector.compare(true);
    detector.compare(true);
    recognition.compare(false);
    assert(!detector.promoted());
    detector.compare(true);
    assert(detector.promoted());
    for (int i = 0; i < 5; ++i) recognition.compare(true);
    assert(recognition.demoted && !recognition.promoted());
    // Native CJ public IDs 0 and 2 share W100. A terminal failure
    // belongs to their compiled graph, not the caller's numerical gate.
    opd_ane::GraphStatus w100, w350, single;
    auto &alias = w100;
    w100.record(EAGAIN);
    assert(!alias.terminal);
    w100.record(EIO);
    assert(alias.terminal == EIO && !w350.terminal && detector.promoted());
    single.record(ENOTSUP);
    assert(single.terminal == ENOTSUP);
    puts("ANE service: symbols, bounds, callbacks and independent gates passed");
}
