// Contract cases of the platform helpers.
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.
#include "framework.hpp"
#include "platform.hpp"
#include "tmpdir.hpp"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

PFF_TEST(contract_platform, a_file_that_cannot_be_examined_is_not_absent) {
  const pfftest::TempDir dir("examine");
  dir.write_raw("fabric.snapshot", {std::byte{1}});
  const std::filesystem::path path = dir.file("fabric.snapshot");
  // While this handle is open the file exists, and nobody can ask for its attributes.
  const HANDLE handle = ::CreateFileW(path.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  PFF_REQUIRE(handle != INVALID_HANDLE_VALUE);
  FILE_DISPOSITION_INFO leaving{TRUE};
  const bool marked = ::SetFileInformationByHandle(handle, FileDispositionInfo, &leaving, sizeof(leaving)) != 0;
  const bool present = pff::platform::file_exists(path);
  ::CloseHandle(handle);
  PFF_CHECK(marked);
  PFF_CHECK(present);
  PFF_CHECK(!pff::platform::file_exists(path));
}
#endif

PFF_TEST_MAIN()
