#if defined(_WIN32)

#include <huxerui/remote_render_local.h>

#include "protocol.h"
#include "windows_transport.h"

#include <algorithm>

namespace huxerui::remote_render {
namespace {

using detail::LocalSecurityAttributes;
using detail::SharedFrameHandle;
using detail::ThrowWindowsError;
using detail::WindowsHandle;

constexpr std::string_view pipe_prefix = R"(\\.\pipe\huxerui-render-)";
constexpr std::uint32_t mapping_tag = 0;

/// Owns a duplex pipe and provides a common stop token for its pending operations.
class Pipe final {
public:
  /// @param handle Open overlapped pipe endpoint to retain.
  explicit Pipe(WindowsHandle handle) : handle_(std::move(handle)) {}

  /// @return Borrowed pipe handle for the lifetime of this endpoint.
  HANDLE Handle() const noexcept {
    return handle_.Get();
  }

  /// @return Token requested when the endpoint retires.
  std::stop_token StopToken() const noexcept {
    return closed_.get_token();
  }

  /// Requests cancellation of outstanding operations and prevents further I/O.
  void Stop() noexcept {
    closed_.request_stop();
  }

private:
  WindowsHandle handle_;
  std::stop_source closed_;
};

/// Starts one overlapped operation on a worker and waits for completion or cancellation.
/// @param pipe Endpoint that owns the Windows handle through completion.
/// @param stop Operation cancellation requested by the calling task or stream.
/// @param transferred Receives the number of bytes transferred on success.
/// @param start Windows call accepting the event-backed overlapped operation.
/// @return ERROR_SUCCESS or the failure reported by Windows.
template<class Start>
DWORD PipeOperation(const Pipe& pipe, std::stop_token stop, DWORD& transferred, Start start) {
  const auto closed = pipe.StopToken();
  if (stop.stop_requested() || closed.stop_requested()) return ERROR_OPERATION_ABORTED;

  const WindowsHandle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
  if (!event) return GetLastError();
  OVERLAPPED operation{};
  operation.hEvent = event.Get();
  if (!start(&operation)) {
    const DWORD error = GetLastError();
    if (error != ERROR_IO_PENDING) return error;
  }
  const auto cancel = [&] { CancelIoEx(pipe.Handle(), &operation); };
  const std::stop_callback cancel_task(stop, cancel);
  const std::stop_callback cancel_pipe(closed, cancel);
  return GetOverlappedResult(pipe.Handle(), &operation, &transferred, TRUE) ? ERROR_SUCCESS : GetLastError();
}

/// @param action Description of the failed pipe operation.
/// @param error Error returned by Windows.
/// @return Stream error with the system diagnostic.
IoError PipeError(const char* action, DWORD error) {
  return {IoErrorCode::Io, std::system_error(static_cast<int>(error), std::system_category(), action).what()};
}

/// @param stop Cancellation token for the read.
/// @param pipe Endpoint to read from.
/// @param count Maximum number of bytes to return.
/// @return Owned bytes, empty on peer closure, or a pipe error.
IoResult<Bytes> ReadPipe(std::stop_token stop, std::shared_ptr<Pipe> pipe, std::size_t count) {
  Bytes bytes(std::min<std::size_t>(count, MAXDWORD));
  DWORD received = 0;
  const auto error = PipeOperation(*pipe, stop, received, [&](OVERLAPPED* operation) {
    return ReadFile(pipe->Handle(), bytes.data(), static_cast<DWORD>(bytes.size()), nullptr, operation);
  });
  if (error == ERROR_BROKEN_PIPE || error == ERROR_PIPE_NOT_CONNECTED || error == ERROR_NO_DATA) {
    return IoResult<Bytes>::Success({});
  }
  if (error != ERROR_SUCCESS) return IoResult<Bytes>::Failure(PipeError("Read local render pipe", error));
  bytes.resize(received);
  return IoResult<Bytes>::Success(std::move(bytes));
}

/// @param stop Cancellation token for the write.
/// @param pipe Endpoint to write to.
/// @param bytes Complete packet to deliver.
/// @return Success after all bytes are delivered, or a pipe error.
IoResult<void> WritePipe(std::stop_token stop, std::shared_ptr<Pipe> pipe, Bytes bytes) {
  std::size_t offset = 0;
  while (offset < bytes.size()) {
    const auto size = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, MAXDWORD));
    DWORD written = 0;
    const auto error = PipeOperation(*pipe, stop, written, [&](OVERLAPPED* operation) {
      return WriteFile(pipe->Handle(), bytes.data() + offset, size, nullptr, operation);
    });
    if (error != ERROR_SUCCESS || written == 0) {
      return IoResult<void>::Failure(PipeError("Write local render pipe", error ? error : ERROR_WRITE_FAULT));
    }
    offset += written;
  }
  return IoResult<void>::Success();
}

/// Carries file mapping identifiers in the named pipe's packet payload.
class PipeSharedFrameTransport final : public detail::SharedFrameTransport {
public:
  /// @param pipe Endpoint carrying the render packet and its mapping identifier.
  /// @param executor Executor with a worker available during pending reads.
  PipeSharedFrameTransport(std::shared_ptr<Pipe> pipe, WorkerExecutor executor)
      : pipe_(std::move(pipe)), writer_(std::move(executor)) {}

  /// @param bytes Complete framed packet including its length prefix.
  /// @param handle File mapping to announce, or null to write the unmodified packet.
  /// @return Task completing when the pipe has accepted the bytes.
  Task<IoResult<void>> Write(Bytes bytes, std::shared_ptr<const SharedFrameHandle> handle) override {
    if (handle) {
      const auto payload = std::span(bytes).subspan(sizeof(std::uint32_t));
      const auto& id = handle->Id();
      auto packet = detail::Encode(static_cast<std::uint32_t>(sizeof(mapping_tag) + id.size() + payload.size()),
                                   mapping_tag);
      packet.insert(packet.end(), id.begin(), id.end());
      packet.insert(packet.end(), payload.begin(), payload.end());
      bytes = std::move(packet);
    }
    return writer_.Run(WritePipe, pipe_, std::move(bytes));
  }

  /// @param packet Received payload, advanced past the mapping prefix when present.
  /// @return File mapping reference from the producer, if attached.
  std::shared_ptr<const SharedFrameHandle> TakeReceivedHandle(std::span<const std::byte>& packet) override {
    detail::Decoder header(packet);
    std::uint32_t tag;
    header(tag);
    if (tag != mapping_tag) return {};

    detail::LocalObjectId id;
    const auto encoded = header.ReadBytes(id.size());
    std::ranges::copy(encoded, id.begin());
    packet = packet.subspan(sizeof(tag) + id.size());
    return std::make_shared<SharedFrameHandle>(id);
  }

private:
  std::shared_ptr<Pipe> pipe_;
  WorkerSequence writer_;
};

/// @param pipe Connected endpoint shared by the input and output streams.
/// @return Duplex streams with the named pipe's shared-frame capability.
RenderStreams MakeStreams(std::shared_ptr<Pipe> pipe) {
  auto executor = WorkerExecutor::ThreadPool(2);
  return {
      .input = AsyncInputStream::FromReader([pipe, executor](std::stop_token stop, std::size_t count) {
        return executor.Run(ReadPipe, stop, pipe, count);
      }),
      .output = AsyncOutputStream::FromWriter([pipe, executor](std::stop_token stop, Bytes bytes) {
        return executor.Run(WritePipe, stop, pipe, std::move(bytes));
      }, {}, [pipe] { pipe->Stop(); }),
      .shared_frames = std::make_shared<PipeSharedFrameTransport>(pipe, std::move(executor)),
  };
}

/// @param address ASCII address handed out by the render listener.
/// @return Local Windows pipe path, validated before opening a handle.
std::wstring PipePath(std::string_view address) {
  if (!address.starts_with(pipe_prefix)) throw std::invalid_argument("Invalid local render pipe address");
  const auto suffix = address.substr(pipe_prefix.size());
  if (suffix.size() != detail::LocalObjectId{}.size() * 2 ||
      suffix.find_first_not_of("0123456789abcdef") != std::string_view::npos) {
    throw std::invalid_argument("Invalid local render pipe address");
  }
  return {address.begin(), address.end()};
}

} // namespace

class LocalRenderListener::Impl final {
public:
  /// @param address Local pipe address returned to the launcher.
  /// @param pipe Listening endpoint that will be transferred to the stream on accept.
  Impl(std::string address, std::shared_ptr<Pipe> pipe) : address_(std::move(address)), pipe_(std::move(pipe)) {}

  /// @return Owned address borrowed for the lifetime of this listener.
  const std::string& Address() const noexcept {
    return address_;
  }

  /// @param listener Listener retained until acceptance finishes.
  /// @return A task accepting the single connected peer.
  static Task<RenderStreams> Accept(std::shared_ptr<Impl> listener) {
    if (!listener || !listener->pipe_) throw std::logic_error("Render listener only accepts one peer");
    auto pipe = std::exchange(listener->pipe_, {});
    const WorkerSequence acceptor(WorkerExecutor::ThreadPool(1));
    co_await acceptor.Run([](std::stop_token stop, std::shared_ptr<Pipe> endpoint) {
      DWORD unused = 0;
      const auto error = PipeOperation(*endpoint, stop, unused, [&](OVERLAPPED* operation) {
        return ConnectNamedPipe(endpoint->Handle(), operation);
      });
      if (error != ERROR_SUCCESS && error != ERROR_PIPE_CONNECTED) ThrowWindowsError("Accept local render pipe", error);
    }, pipe);
    co_return MakeStreams(std::move(pipe));
  }

private:
  std::string address_;
  std::shared_ptr<Pipe> pipe_;
};

LocalRenderListener LocalRenderListener::Create() {
  const auto id = detail::MakeLocalObjectId();
  if (!id) throw std::runtime_error("Could not generate a local render pipe address");
  auto address = std::string(pipe_prefix) + detail::LocalObjectSuffix(*id);
  const auto path = PipePath(address);
  LocalSecurityAttributes security;
  WindowsHandle handle(CreateNamedPipeW(
      path.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
      PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_REJECT_REMOTE_CLIENTS, 1,
      detail::frame_chunk_size, detail::frame_chunk_size, 0, security.Get()));
  if (!handle) ThrowWindowsError("Create local render pipe");
  return LocalRenderListener(std::make_shared<Impl>(std::move(address), std::make_shared<Pipe>(std::move(handle))));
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

Task<RenderStreams> ConnectLocalRender(std::string address) {
  auto pipe = co_await RunWorker([](std::wstring path) {
    WindowsHandle handle(CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                    FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr));
    if (!handle) ThrowWindowsError("Connect local render pipe");
    return std::make_shared<Pipe>(std::move(handle));
  }, PipePath(address));
  co_return MakeStreams(std::move(pipe));
}

} // namespace huxerui::remote_render

#endif
