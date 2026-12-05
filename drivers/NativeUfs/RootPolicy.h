// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

// The packed layout identifies a candidate. Only vr_open authenticates the
// envelope and publishes a usable view of its block hashes.
static const NativeVerifiedBlockPolicy *ufsSelectPolicy (const RootWindow &window,
    const NativeVerifiedBlockPolicy *policies, uint64_t count, const char **why)
{
  if (!count || count > 16) {
    *why = "policy count invalid";
    return nullptr;
  }
  const NativeVerifiedBlockPolicy *selected = nullptr;
  for (uint64_t i = 0; i < count; ++i) {
    const auto &policy = policies[i];
    if (!policy.manifest || policy.manifestBytes < VR_HEADER_BYTES + VR_SIGNATURE_BYTES) {
      *why = "policy envelope invalid";
      return nullptr;
    }
    if (le64 (policy.manifest + 24) != window.size || memcmp (policy.manifest + 56, window.sha256, 32))
      continue;
    if (selected) {
      *why = "duplicate window policy";
      return nullptr;
    }
    selected = &policy;
  }
  if (!selected) *why = "no matching window policy";
  return selected;
}

static bool ufsSignedWindowMatches (const RootWindow &window, const vr_view &view)
{
  if (!view.hashes || view.image_bytes != window.size || memcmp (view.image_sha256, window.sha256, 32))
    return false;
#if defined(UFS_ROOT_OS_UUID) || defined(UFS_ROOT_SYSTEMOS_UUID)
  static const uint8_t os[16] = UFS_ROOT_OS_UUID, system[16] = UFS_ROOT_SYSTEMOS_UUID;
  if (!strcmp (window.name, "OS")) return !memcmp (view.volume_uuid, os, sizeof (os));
  if (!strcmp (window.name, "SystemOS")) return !memcmp (view.volume_uuid, system, sizeof (system));
  return false;
#else
  return true;
#endif
}
