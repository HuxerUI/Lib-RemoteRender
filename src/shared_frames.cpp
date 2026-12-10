#include "shared_frames.h"

#if defined(_WIN32)
#include "windows_transport.h"

#include <cstring>
#endif

#if defined(__APPLE__) || defined(__linux__)
#include <unistd.h>
#endif

#if defined(__APPLE__) || (defined(__linux__) && !defined(__ANDROID__))
#include <cstdio>
#include <cstring>
#include <random>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#endif

namespace huxerui::remote_render::detail {

#if defined(_WIN32)

namespace {

/// @param id Identifier announced by the producing process.
/// @return File mapping name in the local session namespace.
std::wstring MappingName(const LocalObjectId& id) {
  const auto suffix = LocalObjectSuffix(id);
  return L"Local\\huxerui-render-frame-" + std::wstring(suffix.begin(), suffix.end());
}

} // namespace

SharedFrameHandle::SharedFrameHandle(LocalObjectId id, void* mapping) noexcept : id_(id), mapping_(mapping) {}

SharedFrameHandle::~SharedFrameHandle() {
  if (mapping_) CloseHandle(mapping_);
}

const LocalObjectId& SharedFrameHandle::Id() const noexcept {
  return id_;
}

#else

SharedFrameHandle::SharedFrameHandle(int descriptor) noexcept : descriptor_(descriptor) {}

SharedFrameHandle::~SharedFrameHandle() {
#if defined(__APPLE__) || defined(__linux__)
  close(descriptor_);
#endif
}

int SharedFrameHandle::Descriptor() const noexcept {
  return descriptor_;
}

#endif

SharedFrameBuffer::SharedFrameBuffer(std::shared_ptr<SharedFrameHandle> handle, void* address,
                                     std::size_t size) noexcept
    : handle_(std::move(handle)), address_(address), size_(size) {}

SharedFrameBuffer::~SharedFrameBuffer() {
#if defined(_WIN32)
  UnmapViewOfFile(address_);
#elif defined(__APPLE__) || (defined(__linux__) && !defined(__ANDROID__))
  munmap(address_, size_);
#endif
}

std::shared_ptr<const SharedFrameHandle> SharedFrameBuffer::Handle() const noexcept {
  return handle_;
}

#if defined(_WIN32)

std::optional<Bytes> SharedFrameHandle::Read(std::size_t size) const {
  if (!size) return std::nullopt;
  const WindowsHandle mapping(OpenFileMappingW(FILE_MAP_READ, FALSE, MappingName(id_).c_str()));
  if (!mapping) return std::nullopt;

  const std::unique_ptr<const void, decltype(&UnmapViewOfFile)> address(
      MapViewOfFile(mapping.Get(), FILE_MAP_READ, 0, 0, size), UnmapViewOfFile);
  if (!address) return std::nullopt;
  const auto* start = static_cast<const std::byte*>(address.get());
  return Bytes(start, start + size);
}

std::unique_ptr<SharedFrameBuffer> SharedFrameBuffer::Create(std::size_t size) {
  if (!size || size > MAXDWORD) return {};
  const auto id = MakeLocalObjectId();
  if (!id) return {};
  LocalSecurityAttributes security;
  const auto name = MappingName(*id);
  WindowsHandle mapping(CreateFileMappingW(INVALID_HANDLE_VALUE, security.Get(), PAGE_READWRITE, 0,
                                          static_cast<DWORD>(size), name.c_str()));
  if (!mapping || GetLastError() == ERROR_ALREADY_EXISTS) return {};

  std::unique_ptr<void, decltype(&UnmapViewOfFile)> address(
      MapViewOfFile(mapping.Get(), FILE_MAP_WRITE, 0, 0, size), UnmapViewOfFile);
  if (!address) return {};
  auto handle = std::make_shared<SharedFrameHandle>(*id, mapping.Get());
  mapping.Release();
  auto buffer = std::unique_ptr<SharedFrameBuffer>(new SharedFrameBuffer(std::move(handle), address.get(), size));
  address.release();
  return buffer;
}

#elif defined(__APPLE__) || (defined(__linux__) && !defined(__ANDROID__))

std::optional<Bytes> SharedFrameHandle::Read(std::size_t size) const {
  if (!size) return std::nullopt;
  struct stat info{};
  // Some systems report the page-rounded allocation. Only the advertised pixels are mapped and copied.
  if (fstat(descriptor_, &info) != 0 || info.st_size < static_cast<off_t>(size)) return std::nullopt;

  const auto address = mmap(nullptr, size, PROT_READ, MAP_SHARED, descriptor_, 0);
  if (address == MAP_FAILED) return std::nullopt;
  struct Mapping {
    const void* address;
    std::size_t size;

    ~Mapping() {
      munmap(const_cast<void*>(address), size);
    }
  } mapping{address, size};

  const auto* start = static_cast<const std::byte*>(address);
  return Bytes(start, start + size);
}

std::unique_ptr<SharedFrameBuffer> SharedFrameBuffer::Create(std::size_t size) {
  if (!size) return {};

  // Release the name as soon as the descriptor has been acquired. Both mappings can outlive the name.
  std::random_device random;
  char name[32];
  std::snprintf(name, sizeof(name), "/hrr-%08x%08x%08x", random(), random(), random());
  const int descriptor = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
  if (descriptor < 0) return {};
  SharedFrameHandle cleanup(descriptor);
  if (shm_unlink(name) != 0) return {};
  const int owned = fcntl(descriptor, F_DUPFD_CLOEXEC, 0);
  if (owned < 0) return {};
  std::shared_ptr<SharedFrameHandle> handle;
  try {
    handle = std::make_shared<SharedFrameHandle>(owned);
  } catch (...) {
    close(owned);
    throw;
  }
  if (ftruncate(owned, static_cast<off_t>(size)) != 0) return {};
#if defined(__linux__)
  // Reserve backing storage before writing; a full tmpfs can otherwise fail with SIGBUS.
  if (posix_fallocate(owned, 0, static_cast<off_t>(size)) != 0) return {};
#endif

  auto address = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, owned, 0);
  if (address == MAP_FAILED) return {};
  try {
    return std::unique_ptr<SharedFrameBuffer>(new SharedFrameBuffer(std::move(handle), address, size));
  } catch (...) {
    munmap(address, size);
    throw;
  }
}

#else

std::optional<Bytes> SharedFrameHandle::Read(std::size_t) const {
  return std::nullopt;
}

std::unique_ptr<SharedFrameBuffer> SharedFrameBuffer::Create(std::size_t) {
  return {};
}

#endif

bool SharedFrameBuffer::Write(std::span<const std::byte> pixels) const {
#if defined(_WIN32) || defined(__APPLE__) || (defined(__linux__) && !defined(__ANDROID__))
  if (pixels.size() != size_) return false;
  std::memcpy(address_, pixels.data(), size_);
  return true;
#else
  return false;
#endif
}

} // namespace huxerui::remote_render::detail
