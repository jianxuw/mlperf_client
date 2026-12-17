#pragma once

#include <cstdint>
#include <string_view>

namespace cil::IHV::infer {

// The request is normalized to lower case by WindowsML configuration handling.
// Hardware identity must not depend on the adapter's editable display name.
constexpr bool MatchesVendorId(std::string_view requested_vendor,
                               uint32_t vendor_id) {
  if (requested_vendor.empty()) return true;
  if (requested_vendor == "amd")
    return vendor_id == 0x1002 || vendor_id == 0x1022;
  if (requested_vendor == "intel") return vendor_id == 0x8086;
  if (requested_vendor == "nvidia") return vendor_id == 0x10de;
  if (requested_vendor == "qualcomm")
    return vendor_id == 0x17cb || vendor_id == 0x5143;
  if (requested_vendor == "microsoft") return vendor_id == 0x1414;
  return false;
}

}  // namespace cil::IHV::infer
