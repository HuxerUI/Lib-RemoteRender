#include "channel.h"
#include "drawing_commands.h"

#include <algorithm>
#include <map>
#include <unordered_map>

namespace huxerui::remote_render {
namespace {

Task<Bitmap> FrameToBitmap(RemoteFrameInfo info, Bytes data, Bitmap pixels) {
  if (pixels.HasValue()) co_return pixels;
  if (!detail::ValidViewport(info.viewport, info.pixel_scale) ||
      info.pixel_width == 0 || info.pixel_width > detail::max_pixel_extent ||
      info.pixel_height == 0 || info.pixel_height > detail::max_pixel_extent ||
      static_cast<std::uint64_t>(info.pixel_width) * info.pixel_height * 4 > detail::max_frame_size ||
      data.size() > detail::max_frame_size) {
    throw std::invalid_argument("Remote frame exceeds the image budget");
  }
  switch (info.format) {
    case FrameFormat::Rgba8:
      throw std::logic_error("Remote RGBA frame has no pixel storage");
    case FrameFormat::Png: {
      auto image = ImageAsset::FromEncoded(std::move(data), info.pixel_scale);
      if (image.Format() != ImageFormat::Png || image.PixelWidth() != info.pixel_width ||
          image.PixelHeight() != info.pixel_height) {
        throw std::invalid_argument("Remote PNG does not match frame metadata");
      }
      co_return co_await image.DecodeAsync();
    }
    case FrameFormat::DrawingCommands: {
      // Use the scene drawing type across SDK versions.
      decltype(RenderNode::content) drawing;
      PaintContext paint(drawing, {0, 0, info.viewport.width, info.viewport.height});
      detail::ReplayDrawingCommands(detail::DecodeDrawingCommands(data), paint);
      paint.Finish();
      auto image = drawing.RenderBitmap(info.viewport, info.pixel_scale);
      if (!image.Succeeded()) throw std::runtime_error("Remote drawing commands could not be rasterized");
      co_return std::move(image).Value();
    }
  }
  throw std::invalid_argument("Unknown remote frame format");
}

} // namespace

std::span<const std::byte> RemoteFrame::Data() const noexcept {
  return pixels_.HasValue() ? pixels_.Pixels() : std::span<const std::byte>(encoded_);
}

Task<Bitmap> RemoteFrame::ToBitmapAsync() const {
  return FrameToBitmap(info, encoded_, pixels_);
}

namespace detail {

class ClientSession final : public std::enable_shared_from_this<ClientSession> {
public:
  ClientSession(std::uint64_t id, std::weak_ptr<Channel> channel) : id_(id), channel_(std::move(channel)) {}

  ~ClientSession() {
    Close();
  }

  std::function<void()> Subscribe(RenderEvents events) {
    if (!open_) return {};
    const auto id = ++subscriber_id_;
    events_.emplace(id, std::move(events));
    return [self = weak_from_this(), id] {
      if (auto session = self.lock()) session->events_.erase(id);
    };
  }

  template<class... T>
  void Send(Message kind, T... fields) {
    if (open_) {
      if (auto channel = channel_.lock()) channel->Send(kind, id_, std::move(fields)...);
    }
  }

  template<class... T>
  std::uint64_t SendOrdered(Message kind, T... fields) {
    if (!open_) return 0;
    const auto sequence = ++sequence_;
    Send(kind, sequence, std::move(fields)...);
    return sequence;
  }

  void Receive(Message kind, Decoder& decoder, std::shared_ptr<const SharedFrameHandle> handle) {
    if (!open_) return;
    switch (kind) {
      case Message::Frame:
        BeginFrame(decoder, std::move(handle));
        break;
      case Message::FrameChunk:
        AppendFrame(decoder);
        break;
      case Message::InputResult:
        Deliver<InputResult>(decoder, &RenderEvents::input_result);
        break;
      case Message::Text:
        Deliver<std::optional<RemoteTextInput>>(decoder, &RenderEvents::text_input);
        break;
      case Message::TextResult:
        Deliver<RemoteTextResult>(decoder, &RenderEvents::text_result);
        break;
      case Message::Error:
        Deliver<RenderError>(decoder, &RenderEvents::error);
        break;
      case Message::Closed:
        decoder.Finish();
        End();
        break;
      default:
        throw ProtocolError("Unexpected message from render server");
    }
  }

  void Close() noexcept {
    if (!open_) return;
    try {
      Send(Message::Close);
    } catch (...) {
    }
    End();
  }

  void End(std::optional<RenderError> error = {}) noexcept {
    if (!std::exchange(open_, false)) return;
    latest_.reset();
    pending_.reset();
    auto subscribers = std::move(events_);
    for (auto& [id, events] : subscribers) {
      try {
        if (error && events.error) events.error(*error);
        if (events.closed) events.closed();
      } catch (...) {
      }
    }
  }

  bool IsOpen() const noexcept {
    return open_;
  }

  std::shared_ptr<const RemoteFrame> Latest() const noexcept {
    return latest_;
  }

private:
  template<class T>
  void Notify(const T& value, std::function<void(T)> RenderEvents::* member) {
    auto subscribers = events_;
    for (const auto& [id, events] : subscribers) {
      if (!open_) break;
      if (events_.contains(id) && events.*member) {
        try {
          (events.*member)(value);
        } catch (...) {
        }
      }
    }
  }

  template<class T>
  void Deliver(Decoder& decoder, std::function<void(T)> RenderEvents::* member) {
    T value;
    decoder(value);
    decoder.Finish();
    Notify(value, member);
  }

  void BeginFrame(Decoder& decoder, std::shared_ptr<const SharedFrameHandle> handle) {
    if (pending_) throw ProtocolError("Render server sent overlapping frames");
    auto frame = std::make_shared<RemoteFrame>();
    decoder(frame->info, patch_, frame_size_);
    decoder.Finish();
    const auto& info = frame->info;
    if (info.id == 0 || (latest_ && info.id <= latest_->info.id) ||
        !ValidViewport(info.viewport, info.pixel_scale) || (!patch_ && frame_size_ == 0) || frame_size_ > max_frame_size ||
        info.pixel_width == 0 || info.pixel_width > max_pixel_extent ||
        info.pixel_height == 0 || info.pixel_height > max_pixel_extent ||
        static_cast<std::uint64_t>(info.pixel_width) * info.pixel_height * 4 > max_frame_size ||
        info.format > FrameFormat::DrawingCommands || info.transfer > FrameTransfer::SharedMemory) {
      throw ProtocolError("Invalid remote frame metadata");
    }
    const auto pixel_bytes = static_cast<std::size_t>(info.pixel_width) * info.pixel_height * 4;
    if (patch_) {
      const auto& patch = *patch_;
      if (info.format != FrameFormat::Rgba8 || !latest_ || latest_->info.format != FrameFormat::Rgba8 ||
          latest_->info.id != patch.base || latest_->info.viewport_revision != info.viewport_revision ||
          latest_->info.pixel_width != info.pixel_width || latest_->info.pixel_height != info.pixel_height ||
          latest_->info.pixel_scale != info.pixel_scale || latest_->Data().size() != pixel_bytes ||
          patch.x > info.pixel_width || patch.y > info.pixel_height ||
          patch.width > info.pixel_width - patch.x || patch.height > info.pixel_height - patch.y ||
          static_cast<std::size_t>(patch.width) * patch.height * 4 != frame_size_) {
        throw ProtocolError("Invalid or unavailable render patch baseline");
      }
    } else if (info.format == FrameFormat::Rgba8 && frame_size_ != pixel_bytes) {
      throw ProtocolError("Invalid RGBA render payload size");
    }
    if (info.transfer == FrameTransfer::SharedMemory) {
      if (patch_ || info.format != FrameFormat::Rgba8) {
        throw ProtocolError("Invalid shared render frame");
      }
      auto pixels = handle ? handle->Read(frame_size_) : std::nullopt;
      if (!pixels) {
        Send(Message::FrameRejected, info.id);
        return;
      }
      frame->encoded_ = std::move(*pixels);
      pending_ = std::move(frame);
      PublishFrame();
      return;
    }
    if (handle) throw ProtocolError("Unexpected handle for a byte-stream frame");
    frame->encoded_.reserve(frame_size_);
    pending_ = std::move(frame);
    if (!frame_size_) PublishFrame();
  }

  void AppendFrame(Decoder& decoder) {
    if (!pending_) throw ProtocolError("Unexpected render frame chunk");
    std::uint64_t frame_id;
    Bytes chunk;
    decoder(frame_id, chunk);
    decoder.Finish();
    if (frame_id != pending_->info.id || chunk.empty() || chunk.size() > frame_chunk_size ||
        chunk.size() > frame_size_ - pending_->encoded_.size()) {
      throw ProtocolError("Invalid render frame chunk");
    }
    pending_->encoded_.insert(pending_->encoded_.end(), chunk.begin(), chunk.end());
    if (pending_->encoded_.size() == frame_size_) PublishFrame();
  }

  void PublishFrame() {
    if (auto patch = std::exchange(patch_, {})) {
      const auto row_bytes = static_cast<std::size_t>(patch->width) * 4;
      const auto stride = static_cast<std::size_t>(pending_->info.pixel_width) * 4;
      const auto previous = latest_->Data();
      Bytes pixels(previous.begin(), previous.end());
      for (std::uint32_t row = 0; row < patch->height; ++row) {
        auto destination = pixels.begin() + (patch->y + row) * stride + patch->x * 4;
        std::copy_n(pending_->encoded_.begin() + row * row_bytes, row_bytes, destination);
      }
      pending_->encoded_ = std::move(pixels);
    }
    if (pending_->info.format == FrameFormat::Rgba8) {
      const auto& info = pending_->info;
      pending_->pixels_ = Bitmap::FromRgba8(info.pixel_width, info.pixel_height, std::move(pending_->encoded_),
                                           info.pixel_scale);
    }
    latest_ = std::move(pending_);
    auto complete = latest_;
    Send(Message::FrameAccepted, complete->info.id);
    Notify(complete, &RenderEvents::frame);
  }

  std::uint64_t id_;
  std::weak_ptr<Channel> channel_;
  std::map<std::uint64_t, RenderEvents> events_;
  std::shared_ptr<const RemoteFrame> latest_;
  std::shared_ptr<RemoteFrame> pending_;
  std::optional<PixelPatch> patch_;
  std::uint32_t frame_size_ = 0;
  std::uint64_t subscriber_id_ = 0;
  std::uint64_t sequence_ = 0;
  bool open_ = true;
};

class ClientConnection final : public std::enable_shared_from_this<ClientConnection> {
public:
  explicit ClientConnection(std::shared_ptr<Channel> channel) : channel_(std::move(channel)) {}

  void Start() {
    channel_->Start([weak = weak_from_this()](auto kind, auto id, Decoder& decoder, auto handle) {
      if (auto self = weak.lock()) self->Receive(kind, id, decoder, std::move(handle));
    }, [weak = weak_from_this()](RenderError error) {
      if (auto self = weak.lock()) self->Close(std::move(error));
    });
    channel_->Send(Message::Hello, 0, protocol_version, channel_->SupportsSharedFrames());
  }

  std::shared_ptr<ClientSession> Open(std::string entry_id, RenderOptions options) {
    if (closed_) throw std::logic_error("Render connection is closed");
    if (entry_id.empty() || entry_id.size() > 4096 || !ValidViewport(options.viewport) ||
        options.preferred_format > FrameFormat::DrawingCommands) {
      throw std::invalid_argument("Invalid remote render options");
    }
    std::erase_if(sessions_, [](const auto& item) {
      auto session = item.second.lock();
      return !session || !session->IsOpen();
    });
    if (sessions_.size() >= max_sessions) throw std::logic_error("Render connection is at its session limit");
    auto id = ++session_id_;
    auto session = std::make_shared<ClientSession>(id, channel_);
    sessions_.emplace(id, session);
    channel_->Send(Message::Open, id, std::move(entry_id), std::move(options));
    return session;
  }

  void Close(std::optional<RenderError> error = {}) noexcept {
    if (std::exchange(closed_, true)) return;
    channel_->Stop();
    auto sessions = std::move(sessions_);
    for (auto& [id, weak] : sessions) {
      if (auto session = weak.lock()) session->End(error);
    }
  }

private:
  void Receive(Message kind, std::uint64_t id, Decoder& decoder,
               std::shared_ptr<const SharedFrameHandle> handle) {
    if (handle && (kind != Message::Frame || !shared_frames_)) {
      throw ProtocolError("Unexpected shared render descriptor");
    }
    if (kind == Message::Hello) {
      std::uint32_t version;
      bool peer_shared;
      decoder(version, peer_shared);
      decoder.Finish();
      if (ready_ || id != 0 || version != protocol_version) throw ProtocolError("Incompatible render protocol");
      shared_frames_ = peer_shared && channel_->SupportsSharedFrames();
      ready_ = true;
      return;
    }
    if (!ready_ || id == 0 || id > session_id_) throw ProtocolError("Invalid render session");
    if (auto found = sessions_.find(id); found != sessions_.end()) {
      if (auto session = found->second.lock()) session->Receive(kind, decoder, std::move(handle));
    }
  }

  std::shared_ptr<Channel> channel_;
  std::map<std::uint64_t, std::weak_ptr<ClientSession>> sessions_;
  std::uint64_t session_id_ = 0;
  bool ready_ = false;
  bool shared_frames_ = false;
  bool closed_ = false;
};

} // namespace detail

RenderSubscription::RenderSubscription(std::function<void()> cancel) : cancel_(std::move(cancel)) {}

// Transfer cancellation explicitly. A moved-from function may still contain its target.
RenderSubscription::RenderSubscription(RenderSubscription&& other) noexcept
    : cancel_(std::exchange(other.cancel_, {})) {}

RenderSubscription& RenderSubscription::operator=(RenderSubscription&& other) noexcept {
  if (this != &other) {
    Reset();
    cancel_ = std::exchange(other.cancel_, {});
  }
  return *this;
}

RenderSubscription::~RenderSubscription() {
  Reset();
}

void RenderSubscription::Reset() noexcept {
  if (auto cancel = std::exchange(cancel_, {})) cancel();
}

RenderSession::RenderSession() noexcept = default;

RenderSession::RenderSession(const RenderSession&) noexcept = default;

RenderSession& RenderSession::operator=(const RenderSession&) noexcept = default;

RenderSession::RenderSession(RenderSession&&) noexcept = default;

RenderSession& RenderSession::operator=(RenderSession&&) noexcept = default;

RenderSession::~RenderSession() = default;

RenderSession::RenderSession(std::shared_ptr<detail::ClientSession> session) : session_(std::move(session)) {}

RenderSubscription RenderSession::Subscribe(RenderEvents events) const {
  return session_ ? RenderSubscription(session_->Subscribe(std::move(events))) : RenderSubscription{};
}

void RenderSession::SetViewport(Viewport viewport) const {
  if (!detail::ValidViewport(viewport)) throw std::invalid_argument("Invalid remote render viewport");
  if (session_) session_->Send(detail::Message::Viewport, std::move(viewport));
}

void RenderSession::SetVisible(bool visible) const {
  if (session_) session_->Send(detail::Message::Visible, visible);
}

void RenderSession::RequestFrame() const {
  if (session_) session_->Send(detail::Message::RequestFrame);
}

std::uint64_t RenderSession::SendPointerEvent(std::uint64_t viewport_revision, PointerEvent event) const {
  return session_ ? session_->SendOrdered(detail::Message::Input, viewport_revision, detail::InputEvent{event}) : 0;
}

std::uint64_t RenderSession::SendScrollEvent(std::uint64_t viewport_revision, ScrollInputEvent event) const {
  return session_ ? session_->SendOrdered(detail::Message::Input, viewport_revision, detail::InputEvent{event}) : 0;
}

std::uint64_t RenderSession::SendKeyEvent(std::uint64_t viewport_revision, KeyEvent event) const {
  return session_ ? session_->SendOrdered(detail::Message::Input, viewport_revision,
                                          detail::InputEvent{std::move(event)}) : 0;
}

void RenderSession::SetInputFocus(bool focused) const {
  if (session_) session_->Send(detail::Message::InputFocus, focused);
}

std::uint64_t RenderSession::SendTextInputCommands(TextInputCommandBatch batch) const {
  return session_ ? session_->SendOrdered(detail::Message::TextEdit, std::move(batch)) : 0;
}

void RenderSession::Close() const noexcept {
  if (session_) session_->Close();
}

bool RenderSession::IsOpen() const noexcept {
  return session_ && session_->IsOpen();
}

std::shared_ptr<const RemoteFrame> RenderSession::LatestFrame() const noexcept {
  return session_ ? session_->Latest() : nullptr;
}

bool RenderSession::operator==(const RenderSession&) const noexcept = default;

RenderClient RenderClient::Connect(RenderStreams streams) {
  auto channel = std::make_shared<detail::Channel>(UseApplicationTaskScope(), std::move(streams));
  auto connection = std::make_shared<detail::ClientConnection>(std::move(channel));
  connection->Start();
  return RenderClient(std::move(connection));
}

RenderClient::RenderClient(std::shared_ptr<detail::ClientConnection> connection)
    : connection_(std::move(connection)) {}

RenderClient::RenderClient(RenderClient&&) noexcept = default;

RenderClient& RenderClient::operator=(RenderClient&& other) noexcept {
  if (this != &other) {
    Close();
    connection_ = std::move(other.connection_);
  }
  return *this;
}

RenderClient::~RenderClient() {
  Close();
}

RenderSession RenderClient::OpenSession(std::string entry_id, RenderOptions options) {
  if (!connection_) throw std::logic_error("Render connection is closed");
  return RenderSession(connection_->Open(std::move(entry_id), std::move(options)));
}

void RenderClient::Close() noexcept {
  if (auto connection = std::exchange(connection_, {})) connection->Close();
}

} // namespace huxerui::remote_render
