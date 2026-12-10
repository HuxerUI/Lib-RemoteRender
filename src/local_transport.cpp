#include <huxerui/remote_render_local.h>

#include "shared_frames.h"

#include <stdexcept>

#if defined(__APPLE__) || defined(__linux__) || defined(__ANDROID__)

#include <cerrno>
#include <cstring>
#include <mutex>
#include <system_error>

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace huxerui::remote_render {
namespace {

using detail::SharedFrameHandle;

class Socket final {
public:
  explicit Socket(int descriptor) : descriptor_(descriptor) {}

  ~Socket() {
    if (descriptor_ >= 0) ::close(descriptor_);
  }

  int Get() const noexcept {
    return descriptor_;
  }

  bool StoreReceivedHandle(std::shared_ptr<const SharedFrameHandle> handle) {
    std::lock_guard lock(mutex_);
    if (received_handle_) return false;
    received_handle_ = std::move(handle);
    return true;
  }

  std::shared_ptr<const SharedFrameHandle> TakeReceivedHandle() {
    std::lock_guard lock(mutex_);
    return std::exchange(received_handle_, {});
  }

private:
  int descriptor_;
  std::mutex mutex_;
  std::shared_ptr<const SharedFrameHandle> received_handle_;
};

void CheckSystem(bool succeeded, const char* action) {
  if (!succeeded) throw std::system_error(errno, std::generic_category(), action);
}

void SetSocketOptions(int descriptor) {
  CheckSystem(fcntl(descriptor, F_SETFD, FD_CLOEXEC) == 0, "Set render descriptor inheritance");
  CheckSystem(fcntl(descriptor, F_SETFL, O_NONBLOCK) == 0, "Set render socket to nonblocking mode");
#ifdef SO_NOSIGPIPE
  int value = 1;
  CheckSystem(setsockopt(descriptor, SOL_SOCKET, SO_NOSIGPIPE, &value, sizeof(value)) == 0,
              "Set render socket signal handling");
#endif
}

sockaddr_un SocketAddress(const std::string& path) {
  sockaddr_un address{};
  if (path.empty() || path.size() >= sizeof(address.sun_path) || path.find('\0') != std::string::npos) {
    throw std::invalid_argument("Invalid local render address");
  }
  address.sun_family = AF_UNIX;
  std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
  return address;
}

bool WaitSocket(int descriptor, short event, std::stop_token stop) {
  while (!stop.stop_requested()) {
    pollfd wait{descriptor, event, 0};
    const auto result = poll(&wait, 1, 100);
    if (result > 0) return true;
    if (result < 0 && errno != EINTR) return false;
  }
  return false;
}

IoError SocketIoError(const char* message) {
  return {IoErrorCode::Io, message};
}

bool ReceiveHandle(Socket& socket, msghdr& message) {
  bool valid = (message.msg_flags & MSG_CTRUNC) == 0;
  std::shared_ptr<SharedFrameHandle> received;
  for (auto* header = CMSG_FIRSTHDR(&message); header; header = CMSG_NXTHDR(&message, header)) {
    if (header->cmsg_level != SOL_SOCKET || header->cmsg_type != SCM_RIGHTS ||
        header->cmsg_len < CMSG_LEN(0)) {
      valid = false;
      continue;
    }
    const auto size = header->cmsg_len - CMSG_LEN(0);
    if (size != sizeof(int)) valid = false;
    for (std::size_t offset = 0; offset + sizeof(int) <= size; offset += sizeof(int)) {
      int descriptor;
      std::memcpy(&descriptor, CMSG_DATA(header) + offset, sizeof(descriptor));
      if (!valid || received || fcntl(descriptor, F_SETFD, FD_CLOEXEC) != 0) {
        close(descriptor);
        valid = false;
        continue;
      }
      try {
        received = std::make_shared<SharedFrameHandle>(descriptor);
      } catch (...) {
        close(descriptor);
        throw;
      }
    }
  }
  return valid && (!received || socket.StoreReceivedHandle(std::move(received)));
}

Task<IoResult<Bytes>> ReadSocket(std::shared_ptr<Socket> socket, WorkerExecutor executor,
                               std::stop_token stop, std::size_t length) {
  co_return co_await executor.Run([socket = std::move(socket), stop, length] {
    Bytes result(length);
    while (WaitSocket(socket->Get(), POLLIN, stop)) {
      iovec data{result.data(), result.size()};
      alignas(cmsghdr) unsigned char control[CMSG_SPACE(sizeof(int))]{};
      msghdr message{};
      message.msg_iov = &data;
      message.msg_iovlen = 1;
      message.msg_control = control;
      message.msg_controllen = sizeof(control);
#ifdef MSG_CMSG_CLOEXEC
      constexpr int flags = MSG_CMSG_CLOEXEC;
#else
      constexpr int flags = 0;
#endif
      const auto size = recvmsg(socket->Get(), &message, flags);
      if (size >= 0) {
        if (!ReceiveHandle(*socket, message)) {
          return IoResult<Bytes>::Failure(SocketIoError("Invalid shared render descriptor"));
        }
        result.resize(static_cast<std::size_t>(size));
        return IoResult<Bytes>::Success(std::move(result));
      }
      if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) break;
    }
    return IoResult<Bytes>::Failure(SocketIoError("Could not read from the local render socket"));
  });
}

ssize_t SendBytes(int socket, std::span<std::byte> bytes, const SharedFrameHandle* handle) {
#ifdef MSG_NOSIGNAL
  constexpr int flags = MSG_NOSIGNAL;
#else
  constexpr int flags = 0;
#endif
  if (!handle) return send(socket, bytes.data(), bytes.size(), flags);

  iovec data{bytes.data(), bytes.size()};
  alignas(cmsghdr) unsigned char control[CMSG_SPACE(sizeof(int))]{};
  msghdr message{};
  message.msg_iov = &data;
  message.msg_iovlen = 1;
  message.msg_control = control;
  message.msg_controllen = sizeof(control);
  auto* header = CMSG_FIRSTHDR(&message);
  header->cmsg_level = SOL_SOCKET;
  header->cmsg_type = SCM_RIGHTS;
  header->cmsg_len = CMSG_LEN(sizeof(int));
  const auto descriptor = handle->Descriptor();
  std::memcpy(CMSG_DATA(header), &descriptor, sizeof(descriptor));
  return sendmsg(socket, &message, flags);
}

IoResult<void> WriteAll(std::stop_token stop, std::shared_ptr<Socket> socket, Bytes bytes,
                        std::shared_ptr<const SharedFrameHandle> handle) {
  std::size_t offset = 0;
  while (offset < bytes.size() && WaitSocket(socket->Get(), POLLOUT, stop)) {
    const auto* descriptor = offset == 0 ? handle.get() : nullptr;
    const auto size = SendBytes(socket->Get(), std::span(bytes).subspan(offset), descriptor);
    if (size > 0) {
      offset += static_cast<std::size_t>(size);
    } else if (size < 0 && descriptor &&
               (errno == EACCES || errno == EPERM || errno == EINVAL || errno == ENOTSUP)) {
      // No header bytes were delivered. The peer can reject the announcement and request a stream retry.
      handle.reset();
    } else if (size == 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
      break;
    }
  }
  return offset == bytes.size() ? IoResult<void>::Success()
                                : IoResult<void>::Failure(SocketIoError("Could not write to the local render socket"));
}

class LocalSharedFrameTransport final : public detail::SharedFrameTransport {
public:
  LocalSharedFrameTransport(std::shared_ptr<Socket> socket, WorkerExecutor executor)
      : socket_(std::move(socket)), writer_(std::move(executor)) {}

  Task<IoResult<void>> Write(Bytes bytes, std::shared_ptr<const SharedFrameHandle> handle) override {
    return writer_.Run(WriteAll, socket_, std::move(bytes), std::move(handle));
  }

  std::shared_ptr<const SharedFrameHandle> TakeReceivedHandle(std::span<const std::byte>&) override {
    return socket_->TakeReceivedHandle();
  }

private:
  std::shared_ptr<Socket> socket_;
  WorkerSequence writer_;
};

RenderStreams MakeStreams(std::shared_ptr<Socket> socket) {
  auto executor = WorkerExecutor::ThreadPool(2);
  std::shared_ptr<detail::SharedFrameTransport> shared;
#if !defined(__ANDROID__)
  sockaddr_storage peer{};
  socklen_t length = sizeof(peer);
  if (getpeername(socket->Get(), reinterpret_cast<sockaddr*>(&peer), &length) == 0 && peer.ss_family == AF_UNIX) {
    shared = std::make_shared<LocalSharedFrameTransport>(socket, executor);
  }
#endif
  return {
      AsyncInputStream::FromReader([socket, executor](std::stop_token stop, std::size_t count) {
        return ReadSocket(socket, executor, stop, count);
      }),
      AsyncOutputStream::FromWriter([socket, executor](std::stop_token stop, Bytes bytes) {
        return executor.Run(WriteAll, stop, socket, std::move(bytes), std::shared_ptr<const SharedFrameHandle>{});
      }, {}, [socket] {
        shutdown(socket->Get(), SHUT_RDWR);
      }),
      std::move(shared),
  };
}

} // namespace

class LocalRenderListener::Impl final {
public:
  explicit Impl(std::string directory) : directory_(std::move(directory)), address_(directory_ + "/render") {
    try {
      socket_ = std::make_shared<Socket>(::socket(AF_UNIX, SOCK_STREAM, 0));
      CheckSystem(socket_->Get() >= 0, "Create render listener");
      SetSocketOptions(socket_->Get());
      auto address = SocketAddress(address_);
      CheckSystem(bind(socket_->Get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0,
                  "Bind render listener");
      CheckSystem(listen(socket_->Get(), 1) == 0, "Listen for render peer");
    } catch (...) {
      RemoveAddress();
      throw;
    }
  }

  ~Impl() {
    RemoveAddress();
  }

  const std::string& Address() const noexcept {
    return address_;
  }

  static Task<RenderStreams> Accept(std::shared_ptr<Impl> listener) {
    if (!listener || std::exchange(listener->accepting_, true)) {
      throw std::logic_error("Render listener only accepts one peer");
    }
    auto socket = co_await listener->worker_.Run([](std::stop_token stop, std::shared_ptr<Socket> source) {
      while (WaitSocket(source->Get(), POLLIN, stop)) {
        const auto descriptor = accept(source->Get(), nullptr, nullptr);
        if (descriptor >= 0) {
          auto peer = std::make_shared<Socket>(descriptor);
          SetSocketOptions(descriptor);
          return peer;
        }
        if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) break;
      }
      throw std::runtime_error("Could not accept a local render peer");
    }, listener->socket_);
    listener->RemoveAddress();
    co_return MakeStreams(std::move(socket));
  }

private:
  void RemoveAddress() noexcept {
    if (std::exchange(address_removed_, true)) return;
    unlink(address_.c_str());
    rmdir(directory_.c_str());
  }

  std::string directory_;
  std::string address_;
  std::shared_ptr<Socket> socket_;
  WorkerSequence worker_{WorkerExecutor::ThreadPool(1)};
  bool accepting_ = false;
  bool address_removed_ = false;
};

LocalRenderListener LocalRenderListener::Create() {
#if defined(__ANDROID__)
  auto directory = UseApplication().Directories().cache_directory.Child("rr-XXXXXXXXXX").Path();
#else
  std::string directory = "/tmp/huxerui-render-XXXXXXXXXX";
#endif
  CheckSystem(mkdtemp(directory.data()) != nullptr, "Create private render directory");
  return LocalRenderListener(std::make_shared<Impl>(std::move(directory)));
}

LocalRenderListener::LocalRenderListener(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}

LocalRenderListener::LocalRenderListener(LocalRenderListener&&) noexcept = default;

LocalRenderListener& LocalRenderListener::operator=(LocalRenderListener&&) noexcept = default;

LocalRenderListener::~LocalRenderListener() = default;

std::string LocalRenderListener::Address() const {
  if (!impl_) throw std::logic_error("Render listener has been moved");
  return impl_->Address();
}

Task<RenderStreams> LocalRenderListener::Accept() {
  return Impl::Accept(impl_);
}

Task<RenderStreams> ConnectLocalRender(std::string address_path) {
  auto address = SocketAddress(address_path);
  auto socket = co_await RunWorker([address] {
    auto peer = std::make_shared<Socket>(::socket(AF_UNIX, SOCK_STREAM, 0));
    CheckSystem(peer->Get() >= 0, "Create local render socket");
    CheckSystem(connect(peer->Get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0,
                "Connect local render socket");
    SetSocketOptions(peer->Get());
    return peer;
  });
  co_return MakeStreams(std::move(socket));
}

Task<RenderStreams> ConnectLocalRenderSocket(std::string path) {
  return ConnectLocalRender(std::move(path));
}

RenderStreams AdoptRenderSocket(int descriptor) {
  auto socket = std::make_shared<Socket>(descriptor);
  SetSocketOptions(descriptor);
  return MakeStreams(std::move(socket));
}

} // namespace huxerui::remote_render

#else

namespace huxerui::remote_render {

#if !defined(_WIN32)

LocalRenderListener LocalRenderListener::Create() {
  throw std::runtime_error("Local render transport is unavailable on this platform");
}

LocalRenderListener::LocalRenderListener(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}

LocalRenderListener::LocalRenderListener(LocalRenderListener&&) noexcept = default;

LocalRenderListener& LocalRenderListener::operator=(LocalRenderListener&&) noexcept = default;

LocalRenderListener::~LocalRenderListener() = default;

std::string LocalRenderListener::Address() const {
  throw std::runtime_error("Local render transport is unavailable on this platform");
}

Task<RenderStreams> LocalRenderListener::Accept() {
  throw std::runtime_error("Local render transport is unavailable on this platform");
}

Task<RenderStreams> ConnectLocalRender(std::string) {
  throw std::runtime_error("Local render transport is unavailable on this platform");
}

#endif

Task<RenderStreams> ConnectLocalRenderSocket(std::string) {
  throw std::runtime_error("Local render sockets are unavailable on this platform");
}

RenderStreams AdoptRenderSocket(int) {
  throw std::runtime_error("Local render sockets are unavailable on this platform");
}

} // namespace huxerui::remote_render

#endif
