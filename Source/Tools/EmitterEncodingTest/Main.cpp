// SPDX-License-Identifier: MIT
//
// Encoding test for the code emitter's FEAT_LRCPC3 instructions (LDAPUR/STLUR SIMD&FP,
// LDAP1/STL1, LDIAPP/STILP). It emits each instruction into a plain buffer and compares the
// words with reference encodings; nothing emitted is ever executed (no machine this port
// has run on implements FEAT_LRCPC3, and running one would raise SIGILL).
//
// Reference: Apple clang 2100.4.1.1's assembler (-target arm64-apple-macos11
// -march=armv8.9-a+rcpc3), whose field layout was checked against Arm's A64 instruction
// descriptions (ISA XML release 2025-09: ldapur_fpsimd, stlur_fpsimd, ldiapp, stilp,
// ldap1_advsimd_sngl). Reproduce a value with, for example:
//   echo 'ldapur q0, [x1]' | clang -target arm64-apple-macos11 -march=armv8.9-a+rcpc3 -x assembler -c - -o t.o && otool -tvj t.o
//
//   FEXCoreEmitterEncodingTest [--break N]
// --break N flips bit N of every expected word: the run must then fail (shows the
// comparison can fail). Exit status 0 if every word matches.
#include <CodeEmitter/Emitter.h>
#include <FEXCore/Core/HostFeatures.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <vector>

using namespace ARMEmitter;

namespace {
struct Case {
  const char* Text;
  uint32_t Expected;
  std::function<void(Emitter&)> Emit;
};
} // namespace

int main(int argc, char** argv) {
  int Break = -1;
  if (argc == 3 && !strcmp(argv[1], "--break")) {
    Break = atoi(argv[2]);
  } else if (argc != 1) {
    fprintf(stderr, "usage: %s [--break BIT]\n", argv[0]);
    return 2;
  }
  const std::vector<Case> Cases = {
    // LDAPUR (SIMD&FP)
    {"ldapur b0, [x1]", 0x1d400820, [](Emitter& E) { E.ldapur(BReg::b0, Reg::r1, 0); }},
    {"ldapur h0, [x1]", 0x5d400820, [](Emitter& E) { E.ldapur(HReg::h0, Reg::r1, 0); }},
    {"ldapur s0, [x1]", 0x9d400820, [](Emitter& E) { E.ldapur(SReg::s0, Reg::r1, 0); }},
    {"ldapur d0, [x1]", 0xdd400820, [](Emitter& E) { E.ldapur(DReg::d0, Reg::r1, 0); }},
    {"ldapur q0, [x1]", 0x1dc00820, [](Emitter& E) { E.ldapur(QReg::q0, Reg::r1, 0); }},
    {"ldapur q31, [sp, #-256]", 0x1dd00bff, [](Emitter& E) { E.ldapur(QReg::q31, Reg::rsp, -256); }},
    {"ldapur q5, [x6, #255]", 0x1dcff8c5, [](Emitter& E) { E.ldapur(QReg::q5, Reg::r6, 255); }},
    {"ldapur q17, [x20, #-16]", 0x1ddf0a91, [](Emitter& E) { E.ldapur(QReg::q17, Reg::r20, -16); }},
    {"ldapur d9, [x28, #8]", 0xdd408b89, [](Emitter& E) { E.ldapur(DReg::d9, Reg::r28, 8); }},
    // STLUR (SIMD&FP)
    {"stlur b0, [x1]", 0x1d000820, [](Emitter& E) { E.stlur(BReg::b0, Reg::r1, 0); }},
    {"stlur h0, [x1]", 0x5d000820, [](Emitter& E) { E.stlur(HReg::h0, Reg::r1, 0); }},
    {"stlur s0, [x1]", 0x9d000820, [](Emitter& E) { E.stlur(SReg::s0, Reg::r1, 0); }},
    {"stlur d0, [x1]", 0xdd000820, [](Emitter& E) { E.stlur(DReg::d0, Reg::r1, 0); }},
    {"stlur q0, [x1]", 0x1d800820, [](Emitter& E) { E.stlur(QReg::q0, Reg::r1, 0); }},
    {"stlur q31, [sp, #-256]", 0x1d900bff, [](Emitter& E) { E.stlur(QReg::q31, Reg::rsp, -256); }},
    {"stlur q5, [x6, #255]", 0x1d8ff8c5, [](Emitter& E) { E.stlur(QReg::q5, Reg::r6, 255); }},
    {"stlur q18, [x20, #16]", 0x1d810a92, [](Emitter& E) { E.stlur(QReg::q18, Reg::r20, 16); }},
    {"stlur s30, [x3, #-1]", 0x9d1ff87e, [](Emitter& E) { E.stlur(SReg::s30, Reg::r3, -1); }},
    // LDAP1 / STL1 (64-bit lane)
    {"ldap1 {v0.d}[0], [x1]", 0x0d418420, [](Emitter& E) { E.ldap1(VReg::v0, 0, Reg::r1); }},
    {"ldap1 {v0.d}[1], [x1]", 0x4d418420, [](Emitter& E) { E.ldap1(VReg::v0, 1, Reg::r1); }},
    {"ldap1 {v23.d}[1], [sp]", 0x4d4187f7, [](Emitter& E) { E.ldap1(VReg::v23, 1, Reg::rsp); }},
    {"stl1 {v0.d}[0], [x1]", 0x0d018420, [](Emitter& E) { E.stl1(VReg::v0, 0, Reg::r1); }},
    {"stl1 {v0.d}[1], [x1]", 0x4d018420, [](Emitter& E) { E.stl1(VReg::v0, 1, Reg::r1); }},
    {"stl1 {v31.d}[0], [x30]", 0x0d0187df, [](Emitter& E) { E.stl1(VReg::v31, 0, Reg::r30); }},
    // LDIAPP / STILP
    {"ldiapp x0, x1, [x2]", 0xd9411840, [](Emitter& E) { E.ldiapp(XReg::x0, XReg::x1, Reg::r2); }},
    {"ldiapp w0, w1, [x2]", 0x99411840, [](Emitter& E) { E.ldiapp(WReg::w0, WReg::w1, Reg::r2); }},
    {"ldiapp x0, x1, [x2], #16", 0xd9410840, [](Emitter& E) { E.ldiapp_post(XReg::x0, XReg::x1, Reg::r2); }},
    {"ldiapp x3, x7, [sp]", 0xd9471be3, [](Emitter& E) { E.ldiapp(XReg::x3, XReg::x7, Reg::rsp); }},
    {"stilp x0, x1, [x2]", 0xd9011840, [](Emitter& E) { E.stilp(XReg::x0, XReg::x1, Reg::r2); }},
    {"stilp w0, w1, [x2]", 0x99011840, [](Emitter& E) { E.stilp(WReg::w0, WReg::w1, Reg::r2); }},
    {"stilp x0, x1, [x2, #-16]!", 0xd9010840, [](Emitter& E) { E.stilp_pre(XReg::x0, XReg::x1, Reg::r2); }},
    {"stilp x29, x30, [x5]", 0xd91e18bd, [](Emitter& E) { E.stilp(XReg::x29, XReg::x30, Reg::r5); }},
    // Existing FEAT_LRCPC2 forms, as a check of the harness itself.
    {"ldapur x0, [x1]", 0xd9400020, [](Emitter& E) { E.ldapur(XReg::x0, Reg::r1, 0); }},
    {"stlur x0, [x1]", 0xd9000020, [](Emitter& E) { E.stlur(XReg::x0, Reg::r1, 0); }},
  };

  alignas(16) uint8_t Buffer[64];
  int Failures = 0;
  for (const auto& C : Cases) {
    memset(Buffer, 0, sizeof(Buffer));
    Emitter E(Buffer, sizeof(Buffer));
    C.Emit(E);
    uint32_t Got = 0;
    memcpy(&Got, Buffer, 4);
    const uint32_t Want = Break >= 0 ? C.Expected ^ (1U << Break) : C.Expected;
    const bool OneWord = E.GetCursorOffset() == 4;
    if (Got != Want || !OneWord) {
      ++Failures;
      printf("FAIL %-28s got 0x%08x, expected 0x%08x%s\n", C.Text, Got, Want, OneWord ? "" : " (not exactly one word)");
    } else {
      printf("ok   %-28s 0x%08x\n", C.Text, Got);
    }
  }
  printf("%zu encodings, %d wrong%s\n", Cases.size(), Failures, Break >= 0 ? " (--break: expected to fail)" : "");

  // The code cache's machine bucket (HostFeatures::HashForCaching) must tell a host with
  // FEAT_LRCPC3 from one without, since VECTORTSOLRCPC3 emits FEAT_LRCPC3 code; and a host
  // without it must hash as before the field moved into the hashed word.
  {
    FEXCore::HostFeatures Without {}, With {};
    Without.SupportsRCPC = With.SupportsRCPC = 1;
    With.SupportsLRCPC3 = 1;
    const uint64_t HW = Without.HashForCaching().HostFeaturesHash, HL = With.HashForCaching().HostFeaturesHash;
    const bool Differs = HW != HL;
    const bool Unchanged = HW == (1ULL << 9); // only SupportsRCPC ([9]) set
    printf("%s cache hash with and without FEAT_LRCPC3: 0x%016llx, 0x%016llx\n", Differs && Unchanged ? "ok  " : "FAIL",
           (unsigned long long)HW, (unsigned long long)HL);
    Failures += Differs && Unchanged ? 0 : 1;
  }
  return Failures ? 1 : 0;
}
