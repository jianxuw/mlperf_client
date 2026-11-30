#include "../src/CIL/IHV/WindowsML/src/vendor_id.h"

using cil::IHV::infer::MatchesVendorId;

// Renaming an AMD adapter to "Ryzen 9" cannot affect numeric vendor matching.
static_assert(MatchesVendorId("amd", 0x1002));
static_assert(MatchesVendorId("amd", 0x1022));
static_assert(!MatchesVendorId("amd", 0x10de));
static_assert(!MatchesVendorId("amd", 0));
static_assert(MatchesVendorId("intel", 0x8086));
static_assert(MatchesVendorId("nvidia", 0x10de));
static_assert(MatchesVendorId("qualcomm", 0x17cb));
static_assert(MatchesVendorId("qualcomm", 0x5143));
static_assert(!MatchesVendorId("intel", 0x1002));
static_assert(!MatchesVendorId("unknown", 0x1002));
static_assert(MatchesVendorId("", 0));

int main() { return 0; }
