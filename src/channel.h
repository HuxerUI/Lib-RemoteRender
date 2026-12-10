#pragma once

#include "protocol.h"
#include "shared_frames.h"

#include <deque>

namespace huxerui::remote_render::detail {

/// Owns independent read and write tasks. Control messages can run between bounded frame chunks.
class Channel final : public std::enable_shared_from_this<Channel> {
public:
  using Receive = std::function<void(Message, std::uint64_t, Decoder&,
                                    std::shared_ptr<const SharedFrameHandle>)>;
  using Closed = std::function<void(RenderError)>;

  Channel(TaskScope scope, RenderStreams streams);

  void Start(Receive receive, Closed closed);

  template<class... T>
  void Send(Message kind, std::uint64_t session, T... fields) {
    Queue(Encode(kind, session, std::move(fields)...), false);
  }

  bool SupportsSharedFrames() const noexcept;

  void SendFrame(std::uint64_t session, const RemoteFrameInfo& info, Bytes data, std::optional<PixelPatch> patch);

  void SendSharedFrame(std::uint64_t session, RemoteFrameInfo info,
                       std::shared_ptr<const SharedFrameHandle> handle);

  void Stop() noexcept;

private:
  struct Packet {
    Bytes bytes;
    std::shared_ptr<const SharedFrameHandle> handle;
  };

  void Queue(Bytes message, bool frame, std::shared_ptr<const SharedFrameHandle> handle = {});

  void Fail(RenderError error) noexcept;

  static Task<Bytes> ReadExactly(Channel& channel, std::size_t count);

  static Task<void> Read(std::shared_ptr<Channel> channel);

  static Task<void> Write(std::shared_ptr<Channel> channel);

  TaskScope scope_;
  AsyncInputStream input_;
  AsyncOutputStream output_;
  std::shared_ptr<SharedFrameTransport> shared_frames_;
  Receive receive_;
  Closed closed_;
  TaskHandle reader_;
  TaskHandle writer_;
  std::deque<Packet> control_;
  std::deque<Packet> frames_;
  std::size_t control_bytes_ = 0;
  bool writing_ = false;
  bool stopped_ = false;
};

} // namespace huxerui::remote_render::detail
