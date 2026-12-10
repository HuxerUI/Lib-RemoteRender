#pragma once

#include <huxerui/remote_render.h>

#if defined(_WIN32)
#include <array>
#endif

namespace huxerui::remote_render::detail {

#if defined(_WIN32)
using LocalObjectId = std::array<std::byte, 16>;
#endif

/// Identifies a shared pixel allocation and retains any handle owned by this process.
class SharedFrameHandle final {
public:
#if defined(_WIN32)
  /// @param id Identifier for a named file mapping in the local logon session.
  /// @param mapping Optional owning handle retained by the process that created the mapping.
  explicit SharedFrameHandle(LocalObjectId id, void* mapping = nullptr) noexcept;

  /// @return Mapping identifier to send with the shared frame packet.
  const LocalObjectId& Id() const noexcept;
#else
  /// @param descriptor Open descriptor taken over by this handle.
  explicit SharedFrameHandle(int descriptor) noexcept;

  /// @return Borrowed descriptor valid for the lifetime of this handle.
  int Descriptor() const noexcept;
#endif

  SharedFrameHandle(const SharedFrameHandle&) = delete;

  SharedFrameHandle& operator=(const SharedFrameHandle&) = delete;

  ~SharedFrameHandle();

  /// Maps read-only and copies a complete slot into receiver-owned storage.
  /// @param size Exact number of advertised RGBA8 bytes.
  /// @return Owned pixels, or an empty optional if the allocation cannot supply the range.
  std::optional<Bytes> Read(std::size_t size) const;

private:
#if defined(_WIN32)
  LocalObjectId id_;
  void* mapping_;
#else
  int descriptor_;
#endif
};

/// Retains a writable slot until its outstanding frame is acknowledged.
class SharedFrameBuffer final {
public:
  /// Creates a shared allocation backed by a writable process mapping.
  /// @param size Number of RGBA8 bytes to reserve.
  /// @return An owning slot, or null when allocation or mapping is unavailable.
  static std::unique_ptr<SharedFrameBuffer> Create(std::size_t size);

  SharedFrameBuffer(const SharedFrameBuffer&) = delete;

  SharedFrameBuffer& operator=(const SharedFrameBuffer&) = delete;

  ~SharedFrameBuffer();

  /// Copies the complete source pixels into the slot if sizes match.
  /// @param pixels Complete source image in wire row order.
  /// @return True if the slot was updated.
  bool Write(std::span<const std::byte> pixels) const;

  /// @return Handle retained until the slot announcement has been sent.
  std::shared_ptr<const SharedFrameHandle> Handle() const noexcept;

private:
  SharedFrameBuffer(std::shared_ptr<SharedFrameHandle> handle, void* address, std::size_t size) noexcept;

  std::shared_ptr<SharedFrameHandle> handle_;
  void* address_;
  std::size_t size_;
};

/// Supplemental capability of a local byte stream. Packet writes still run in the channel's normal order.
class SharedFrameTransport {
public:
  virtual ~SharedFrameTransport() = default;

  /// @param bytes Complete framed packet with its length prefix.
  /// @param handle Shared allocation to announce, or null to send the packet without an allocation.
  /// @return A task reporting delivery or a transport error.
  virtual Task<IoResult<void>> Write(Bytes bytes, std::shared_ptr<const SharedFrameHandle> handle) = 0;

  /// @param packet Received payload. A transport with an in-band attachment removes its prefix from this view.
  /// @return The shared allocation announced with the packet, if any.
  virtual std::shared_ptr<const SharedFrameHandle> TakeReceivedHandle(std::span<const std::byte>& packet) = 0;
};

} // namespace huxerui::remote_render::detail
