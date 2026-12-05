// SPDX-License-Identifier: BSD-2-Clause-Patent
// Run the production layout, policy selection and 512-byte read path against
// a captured primary GPT and a packed image at its intended LUN address.
#define OPENSSL_SUPPRESS_DEPRECATED
#include <openssl/sha.h>
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>
#include "verified_root.h"
#include "VerifiedBlockPolicy.h"
#include "../RootDiagnostics.h"

extern "C" int vr_host_open(const uint8_t *, size_t, const uint8_t *, uint64_t, vr_view *);
extern "C" int vr_host_block(const vr_view *, uint64_t, const void *, size_t);
using IOReturn = uint32_t;
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnBadArgument = 1, kIOReturnIOError = 2;
constexpr unsigned kDataMax = 131072;
static UfsRootDiagnostics gRootDiagnostic;
static std::ifstream gpt, image;
static uint64_t imageLba, gptBytes;
static IOReturn hostRead4k(uint8_t lun, uint64_t lba, uint32_t blocks, void *data)
{
  assert(!lun && blocks && blocks <= kDataMax / 4096);
  const bool fromImage = lba >= imageLba;
  uint64_t offset = (fromImage ? lba - imageLba : lba) * 4096;
  if (!fromImage && offset + blocks * 4096 > gptBytes) return kIOReturnIOError;
  auto &file = fromImage ? image : gpt;
  file.seekg(offset);
  return file.read(static_cast<char *>(data), blocks * 4096) ? kIOReturnSuccess : kIOReturnIOError;
}
#include "../RootLayout.h"
#include "../RootPolicy.h"
#include "../RootWindowRead.h"

static std::vector<uint8_t> contents(const char *path)
{
  std::ifstream file(path, std::ios::binary | std::ios::ate);
  assert(file && file.tellg() > 0);
  std::vector<uint8_t> data(static_cast<size_t>(file.tellg()));
  file.seekg(0);
  assert(file.read(reinterpret_cast<char *>(data.data()), data.size()));
  return data;
}

struct Readback {
  const vr_view &view;
  SHA256_CTX hash{};
  bool corrupt = false;
  void lock() {}
  void unlock() {}
  IOReturn read(uint64_t lba, uint32_t blocks, uint8_t *data) {
    auto result = hostRead4k(0, lba, blocks, data);
    if (corrupt && !result) data[0] ^= 1;
    return result;
  }
  IOReturn verify(uint64_t index, const void *data, size_t length) {
    return vr_host_block(&view, index, data, length) == VR_OK ? kIOReturnSuccess : kIOReturnIOError;
  }
  uint64_t copy(uint64_t, const uint8_t *data, uint64_t bytes) {
    assert(!corrupt && SHA256_Update(&hash, data, bytes));
    return bytes;
  }
};

int main(int argc, char **argv)
{
  if (argc != 12) return 2;
  gpt.open(argv[1], std::ios::binary | std::ios::ate);
  image.open(argv[2], std::ios::binary | std::ios::ate);
  assert(gpt && image);
  gptBytes = gpt.tellg();
  uint64_t packedBytes = image.tellg();
  auto first = std::stoull(argv[3]), last = std::stoull(argv[4]);
  auto base = std::stoul(argv[5]), limit = std::stoul(argv[6]);
  imageLba = first + base * 256;
  RootLayout layout;
  const char *why = nullptr;
  assert(findRootLayout(&layout, &why, argv[7], std::stoull(argv[8]), base, limit));
  assert(!layout.manifestStatus && layout.windows == 2 && layout.userdataFirst == first &&
         layout.userdataLast == last && layout.imageBytes == base * 1048576ULL + packedBytes);
  const auto os = contents(argv[9]), system = contents(argv[10]), key = contents(argv[11]);
  assert(key.size() == VR_KEY_BYTES);
  const NativeVerifiedBlockPolicy policies[] = {{system.data(), system.size()}, {os.data(), os.size()}};
  uint8_t bounce[kDataMax];
  for (unsigned i = 0; i < layout.windows; ++i) {
    const RootWindow &window = layout.window[i];
    const auto *policy = ufsSelectPolicy(window, policies, 2, &why);
    assert(policy);
    vr_view view{};
    assert(vr_host_open(policy->manifest, policy->manifestBytes, key.data(), 1, &view) == VR_OK);
    assert(ufsSignedWindowMatches(window, view));
    RootWindow swapped = window;
    strcpy(swapped.name, !strcmp(window.name, "OS") ? "SystemOS" : "OS");
    assert(!ufsSignedWindowMatches(swapped, view));
    const NativeVerifiedBlockPolicy duplicate[] = {*policy, *policy};
    assert(!ufsSelectPolicy(window, duplicate, 2, &why));
    // Exercise candidate selection separately from signature verification.
    uint8_t other[VR_HEADER_BYTES + VR_SIGNATURE_BYTES];
    memcpy(other, policy->manifest, sizeof(other));
    other[56] ^= 1;
    const NativeVerifiedBlockPolicy sameCapacity[] = {{other, sizeof(other)}, *policy};
    assert(ufsSelectPolicy(window, sameCapacity, 2, &why) == &sameCapacity[1]);
    RootWindow wrongDigest = window;
    wrongDigest.sha256[0] ^= 1;
    assert(!ufsSelectPolicy(wrongDigest, policies, 2, &why));
    Readback ops{view};
    assert(SHA256_Init(&ops.hash));
    const uint64_t absolute = first * 4096 + window.offset, sectors = window.size / 512;
    for (uint64_t block = 0; block < sectors;) {
      // A 257-sector transfer crosses a 128 KiB transport boundary and
      // changes the 4 KiB alignment of the following request.
      uint64_t count = std::min<uint64_t>(257, sectors - block);
      auto result = ufsReadWindow(ops, absolute, window.size, block, count, bounce);
      assert(result.status == kIOReturnSuccess && result.done == count * 512);
      block += count;
    }
    uint8_t digest[32];
    assert(SHA256_Final(digest, &ops.hash) && !memcmp(digest, view.image_sha256, sizeof(digest)));
    ops.corrupt = true;
    auto damaged = ufsReadWindow(ops, absolute, window.size, sectors - 1, 1, bounce);
    assert(damaged.status == kIOReturnIOError && !damaged.done);
    auto pastEnd = ufsReadWindow(ops, absolute, window.size, sectors - 1, 2, bounce);
    assert(pastEnd.status == kIOReturnBadArgument && !pastEnd.done);
    printf("%s %llu ", window.name, static_cast<unsigned long long>(window.size));
    for (uint8_t value : digest) printf("%02x", value);
    puts("");
  }
}
