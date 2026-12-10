#include "channel.h"

#include <algorithm>

namespace huxerui::remote_render::detail {

Channel::Channel(TaskScope scope, RenderStreams streams)
    : scope_(std::move(scope)), input_(std::move(streams.input)), output_(std::move(streams.output)),
      shared_frames_(std::move(streams.shared_frames)) {}

void Channel::Start(Receive receive, Closed closed) {
  receive_ = std::move(receive);
  closed_ = std::move(closed);
  reader_ = scope_.Launch(Read(shared_from_this()));
}

bool Channel::SupportsSharedFrames() const noexcept {
  return static_cast<bool>(shared_frames_);
}

void Channel::SendFrame(std::uint64_t session, const RemoteFrameInfo& info, Bytes data,
                        std::optional<PixelPatch> patch) {
  if (data.size() > max_frame_size) throw ProtocolError("Frame exceeds the connection budget");

  Queue(Encode(Message::Frame, session, info, patch, static_cast<std::uint32_t>(data.size())), true);
  for (std::size_t offset = 0; offset < data.size(); offset += frame_chunk_size) {
    const auto size = std::min<std::size_t>(data.size() - offset, frame_chunk_size);
    Bytes chunk(data.data() + offset, data.data() + offset + size);
    Queue(Encode(Message::FrameChunk, session, info.id, std::move(chunk)), true);
  }
}

void Channel::SendSharedFrame(std::uint64_t session, RemoteFrameInfo info,
                              std::shared_ptr<const SharedFrameHandle> handle) {
  if (!shared_frames_ || !handle) throw ProtocolError("Shared frames were not negotiated");
  info.transfer = FrameTransfer::SharedMemory;
  const auto pixels = static_cast<std::uint64_t>(info.pixel_width) * info.pixel_height * 4;
  if (!pixels || pixels > max_frame_size) throw ProtocolError("Shared frame exceeds the connection budget");

  Queue(Encode(Message::Frame, session, info, std::optional<PixelPatch>{}, static_cast<std::uint32_t>(pixels)),
        true, std::move(handle));
}

void Channel::Stop() noexcept {
  if (std::exchange(stopped_, true)) return;
  reader_.Cancel();
  writer_.Cancel();
  receive_ = {};
  closed_ = {};
  control_.clear();
  frames_.clear();
}

void Channel::Queue(Bytes message, bool frame, std::shared_ptr<const SharedFrameHandle> handle) {
  if (stopped_) return;
  if (message.size() > max_message_size || (!frame && control_bytes_ + message.size() > 4 * max_message_size)) {
    throw ProtocolError("Render message exceeds the connection budget");
  }

  Bytes packet = Encode(static_cast<std::uint32_t>(message.size()));
  packet.insert(packet.end(), message.begin(), message.end());
  if (frame) {
    frames_.push_back({std::move(packet), std::move(handle)});
  } else {
    control_bytes_ += packet.size();
    control_.push_back({std::move(packet), {}});
  }
  if (!std::exchange(writing_, true)) writer_ = scope_.Launch(Write(shared_from_this()));
}

void Channel::Fail(RenderError error) noexcept {
  auto closed = std::move(closed_);
  Stop();
  if (closed) {
    try {
      closed(std::move(error));
    } catch (...) {
    }
  }
}

Task<Bytes> Channel::ReadExactly(Channel& channel, std::size_t count) {
  Bytes buffer;
  while (buffer.size() < count) {
    auto read = co_await channel.input_.ReadAsync(count - buffer.size());
    if (!read.Succeeded()) throw std::runtime_error(read.Error().message);
    if (read.Value().empty()) throw std::runtime_error("Render transport closed");
    auto& chunk = read.Value();
    buffer.insert(buffer.end(), chunk.begin(), chunk.end());
  }
  co_return buffer;
}

Task<void> Channel::Read(std::shared_ptr<Channel> channel) {
  try {
    while (!channel->stopped_) {
      auto header = co_await ReadExactly(*channel, sizeof(std::uint32_t));
      Decoder length(header);
      std::uint32_t size;
      length(size);
      if (size < 12 || size > max_message_size) throw ProtocolError("Invalid render packet size");
      auto packet = co_await ReadExactly(*channel, size);
      std::span<const std::byte> payload(packet);
      auto handle = channel->shared_frames_ ? channel->shared_frames_->TakeReceivedHandle(payload) : nullptr;
      Decoder message(payload);
      Message kind;
      std::uint64_t session;
      message(kind, session);
      auto receive = channel->receive_;
      if (receive) receive(kind, session, message, std::move(handle));
    }
  } catch (const ProtocolError& error) {
    channel->Fail({RenderErrorCode::ProtocolError, error.what()});
  } catch (const std::exception& error) {
    channel->Fail({RenderErrorCode::Disconnected, error.what()});
  }
}

Task<void> Channel::Write(std::shared_ptr<Channel> channel) {
  try {
    while (!channel->control_.empty() || !channel->frames_.empty()) {
      const bool control = !channel->control_.empty();
      auto& queue = control ? channel->control_ : channel->frames_;
      auto packet = std::move(queue.front());
      queue.pop_front();
      if (control) channel->control_bytes_ -= packet.bytes.size();
      auto write = packet.handle ? channel->shared_frames_->Write(std::move(packet.bytes), std::move(packet.handle))
                                 : channel->output_.WriteAsync(std::move(packet.bytes));
      auto result = co_await std::move(write);
      if (!result.Succeeded()) throw std::runtime_error(result.Error().message);
    }
    channel->writing_ = false;
  } catch (const std::exception& error) {
    channel->Fail({RenderErrorCode::Disconnected, error.what()});
  }
}

} // namespace huxerui::remote_render::detail
