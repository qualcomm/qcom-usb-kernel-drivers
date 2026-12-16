// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause

#pragma once
// Workaround for a bug in Windows SDK 10.0.26100.0 where winnt.h references
// _CountOneBits64, an intrinsic that is not available in the ARM64 MSVC
// compiler. Defining it as __popcnt64 (the correct ARM64 equivalent) before
// windows.h is included prevents the C3861 "identifier not found" error.
#if defined(_M_ARM64) && !defined(_CountOneBits64)
#include <intrin.h>
#define _CountOneBits64 __popcnt64
#endif
#include <windows.h>
#include <string>

constexpr const wchar_t *uninstall_registry_key =
    L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Qualcomm USB Drivers";

struct InstallationInfo
{
    std::wstring publisher;
    std::wstring displayName;
    std::wstring displayVersion;
    std::wstring installLocation;
    std::wstring uninstallString;
    DWORD estimatedSizeKB = 0;
};

// Registration functions - return ERROR_SUCCESS (0) on success, Win32 error code on failure.
DWORD register_installation(const InstallationInfo &info);
DWORD unregister_installation();
bool is_installation_registered();
std::wstring get_registered_install_location();
std::wstring get_registered_install_version();
