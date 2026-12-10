#pragma once

#include <huxerui/remote_render.h>

#include <algorithm>
#include <cstddef>
#include <deque>
#include <memory>
#include <optional>
#include <utility>

namespace preview {

namespace detail {

/// Buffers one direction of a connection whose endpoints use the same application thread.
class PreviewByteStream final {
public:
  /// Reads up to the requested number of bytes, suspending until a write or close if needed.
  /// @param maximum_bytes Positive upper bound for the returned chunk.
  /// @return The next chunk, or an empty chunk after the writer closes and the buffer drains.
  huxerui::Task<huxerui::IoResult<huxerui::Bytes>> Read(std::size_t maximum_bytes) {
    if (pending_.empty() && !closed_) {
      co_await huxerui::AwaitCallback<void>([this](huxerui::CallbackCompletion<void> ready) {
        reader_ = std::move(ready);
        return [this] { reader_.reset(); };
      });
    }
    if (pending_.empty()) co_return huxerui::Bytes{};

    const auto& front = pending_.front();
    const auto count = std::min(maximum_bytes, front.size() - offset_);
    huxerui::Bytes bytes(front.data() + offset_, front.data() + offset_ + count);
    offset_ += count;
    if (offset_ == front.size()) {
      pending_.pop_front();
      offset_ = 0;
    }
    co_return bytes;
  }

  /// Queues the supplied bytes and wakes a pending reader.
  /// @param bytes Nonempty payload transferred from the output stream.
  /// @return Success after the payload is queued.
  huxerui::Task<huxerui::IoResult<void>> Write(huxerui::Bytes bytes) {
    pending_.push_back(std::move(bytes));
    WakeReader();
    co_return huxerui::IoResult<void>::Success();
  }

  /// Signals the end of the stream while allowing the reader to drain queued bytes.
  void Close() noexcept {
    closed_ = true;
    WakeReader();
  }

private:
  /// Resumes the single waiting read when the queue or end-of-stream state changes.
  void WakeReader() noexcept {
    if (auto reader = std::exchange(reader_, std::nullopt)) reader->Complete();
  }

  std::deque<huxerui::Bytes> pending_;
  std::size_t offset_ = 0;
  std::optional<huxerui::CallbackCompletion<void>> reader_;
  bool closed_ = false;
};

} // namespace detail

/// Creates a duplex byte stream for an embedded preview on one application thread.
/// @return The server and client endpoints, in that order.
inline std::pair<huxerui::remote_render::RenderStreams, huxerui::remote_render::RenderStreams> MakePreviewByteStreams() {
  const auto endpoint = [](std::shared_ptr<detail::PreviewByteStream> input,
                           std::shared_ptr<detail::PreviewByteStream> output) {
    return huxerui::remote_render::RenderStreams{
        .input = huxerui::AsyncInputStream::FromReader([input](std::stop_token, std::size_t maximum_bytes) {
          return input->Read(maximum_bytes);
        }),
        .output = huxerui::AsyncOutputStream::FromWriter(
            [output](std::stop_token, huxerui::Bytes bytes) { return output->Write(std::move(bytes)); },
            [output](std::stop_token) -> huxerui::Task<huxerui::IoResult<void>> {
              output->Close();
              co_return huxerui::IoResult<void>::Success();
            },
            [output] { output->Close(); }),
    };
  };

  auto to_server = std::make_shared<detail::PreviewByteStream>();
  auto to_client = std::make_shared<detail::PreviewByteStream>();
  return {endpoint(to_server, to_client), endpoint(to_client, to_server)};
}

} // namespace preview
