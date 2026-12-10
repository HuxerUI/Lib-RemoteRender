#pragma once

#include "shared_frames.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>

#include <cstddef>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace huxerui::remote_render::detail {

/// Owns a Windows kernel handle returned by either a file or an object creation function.
class WindowsHandle final {
public:
  /// @param handle Handle to close on destruction, or an empty value.
  explicit WindowsHandle(HANDLE handle) noexcept : handle_(handle) {}

  WindowsHandle(const WindowsHandle&) = delete;
  WindowsHandle& operator=(const WindowsHandle&) = delete;

  WindowsHandle(WindowsHandle&& other) noexcept : handle_(other.Release()) {}

  ~WindowsHandle() {
    if (*this) CloseHandle(handle_);
  }

  /// @return True if this object owns a valid handle.
  explicit operator bool() const noexcept {
    return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE;
  }

  /// @return Borrowed handle, valid while this object retains it.
  HANDLE Get() const noexcept {
    return handle_;
  }

  /// @return Handle transferred to the caller, leaving this object empty.
  HANDLE Release() noexcept {
    return std::exchange(handle_, nullptr);
  }

private:
  HANDLE handle_;
};

/// Reports a system failure with the Windows error code.
/// @param action Description of the failed operation.
/// @param error Error code from the failed Windows call.
inline void ThrowWindowsError(const char* action, DWORD error = GetLastError()) {
  throw std::system_error(static_cast<int>(error), std::system_category(), action);
}

/// Provides a non-inheritable security descriptor restricted to the current logon session.
class LocalSecurityAttributes final {
public:
  LocalSecurityAttributes() {
    HANDLE raw_token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw_token)) ThrowWindowsError("Open render process token");
    const WindowsHandle token(raw_token);
    DWORD size = 0;
    GetTokenInformation(token.Get(), TokenLogonSid, nullptr, 0, &size);
    if (size == 0) ThrowWindowsError("Measure render logon identity");
    std::vector<std::byte> groups(size);
    if (!GetTokenInformation(token.Get(), TokenLogonSid, groups.data(), size, &size)) {
      ThrowWindowsError("Read render logon identity");
    }
    const auto& logon = *reinterpret_cast<const TOKEN_GROUPS*>(groups.data());
    if (logon.GroupCount != 1) throw std::runtime_error("Render logon identity is unavailable");

    const auto sid = logon.Groups[0].Sid;
    const auto acl_size = static_cast<DWORD>(sizeof(ACL) + offsetof(ACCESS_ALLOWED_ACE, SidStart)) + GetLengthSid(sid);
    acl_.resize(acl_size);
    auto* acl = reinterpret_cast<ACL*>(acl_.data());
    if (!InitializeAcl(acl, acl_size, ACL_REVISION) ||
        !AddAccessAllowedAce(acl, ACL_REVISION, GENERIC_ALL, sid) ||
        !InitializeSecurityDescriptor(&descriptor_, SECURITY_DESCRIPTOR_REVISION) ||
        !SetSecurityDescriptorDacl(&descriptor_, TRUE, acl, FALSE)) {
      ThrowWindowsError("Set render object permissions");
    }
  }

  LocalSecurityAttributes(const LocalSecurityAttributes&) = delete;
  LocalSecurityAttributes& operator=(const LocalSecurityAttributes&) = delete;

  /// @return Attributes borrowed for a single Windows object creation call.
  SECURITY_ATTRIBUTES* Get() noexcept {
    return &attributes_;
  }

private:
  std::vector<std::byte> acl_;
  SECURITY_DESCRIPTOR descriptor_{};
  SECURITY_ATTRIBUTES attributes_{sizeof(SECURITY_ATTRIBUTES), &descriptor_, FALSE};
};

/// @return An identifier from the system random generator, or an empty optional on failure.
inline std::optional<LocalObjectId> MakeLocalObjectId() {
  LocalObjectId id;
  if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(id.data()), static_cast<ULONG>(id.size()),
                      BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) return std::nullopt;
  return id;
}

/// @param id Binary object identifier.
/// @return Lowercase ASCII hex used as the suffix of the Windows object name.
inline std::string LocalObjectSuffix(const LocalObjectId& id) {
  constexpr char digits[] = "0123456789abcdef";
  std::string suffix;
  suffix.reserve(id.size() * 2);
  for (std::byte byte : id) {
    const unsigned value = std::to_integer<unsigned>(byte);
    suffix.push_back(digits[value >> 4]);
    suffix.push_back(digits[value & 15]);
  }
  return suffix;
}

} // namespace huxerui::remote_render::detail
