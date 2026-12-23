#include "channel.h"
#include "drawing_commands.h"

#include <algorithm>
#include <cstring>
#include <map>

namespace huxerui::remote_render::detail {
namespace {

class TextEndpoint final : public PlatformTextInput {
public:
  using Changed = std::function<void()>;

  explicit TextEndpoint(Changed changed) : changed_(std::move(changed)) {}

  void Start(TextInputSessionId, const TextInputConfiguration& configuration, const TextInputState& state,
             const TextInputGeometry& geometry) override {
    current = RemoteTextInput{.configuration = configuration, .state = state, .geometry = geometry,
                              .context = {}, .keyboard_visible = {}};
    changed_();
  }

  void Update(TextInputSessionId id, const TextInputState& state, const TextInputGeometry& geometry) override {
    if (!current || current->state.session_id != id) return;
    current->state = state;
    current->geometry = geometry;
    changed_();
  }

  void Restart(TextInputSessionId id, const TextInputConfiguration& configuration, const TextInputState& state,
               const TextInputGeometry& geometry) override {
    if (!current || current->state.session_id != id) return;
    current->configuration = configuration;
    Update(id, state, geometry);
  }

  void Stop(TextInputSessionId id) override {
    if (!current || current->state.session_id != id) return;
    current.reset();
    changed_();
  }

  void RequestShowKeyboard(TextInputSessionId id) override {
    SetKeyboard(id, true);
  }

  void RequestHideKeyboard(TextInputSessionId id) override {
    SetKeyboard(id, false);
  }

  std::optional<RemoteTextInput> current;

private:
  void SetKeyboard(TextInputSessionId id, bool visible) {
    if (!current || current->state.session_id != id) return;
    current->keyboard_visible = visible;
    changed_();
  }

  Changed changed_;
};

struct PixelBaseline {
  RemoteFrameInfo info;
  Bitmap bitmap;
};

std::optional<PixelPatch> EncodeDamage(const PixelBaseline& base, const RemoteFrameInfo& info,
                                       const Bitmap& bitmap, Bytes& frame) {
  if (base.info.id == 0 || base.info.viewport_revision != info.viewport_revision ||
      base.info.pixel_width != info.pixel_width || base.info.pixel_height != info.pixel_height ||
      base.info.pixel_scale != info.pixel_scale) {
    return std::nullopt;
  }

  auto previous = base.bitmap.Pixels();
  auto current = bitmap.Pixels();
  std::uint32_t left = info.pixel_width;
  std::uint32_t top = info.pixel_height;
  std::uint32_t right = 0;
  std::uint32_t bottom = 0;
  const auto stride = static_cast<std::size_t>(info.pixel_width) * 4;
  for (std::uint32_t y = 0; y < info.pixel_height; ++y) {
    const auto offset = static_cast<std::size_t>(y) * stride;
    if (std::memcmp(previous.data() + offset, current.data() + offset, stride) == 0) continue;
    top = std::min(top, y);
    bottom = y + 1;
    for (std::uint32_t x = 0; x < info.pixel_width; ++x) {
      const auto pixel = offset + static_cast<std::size_t>(x) * 4;
      if (std::memcmp(previous.data() + pixel, current.data() + pixel, 4) != 0) {
        left = std::min(left, x);
        right = std::max(right, x + 1);
      }
    }
  }
  if (!bottom) return PixelPatch{.base = base.info.id};
  PixelPatch patch{base.info.id, left, top, right - left, bottom - top};
  const auto row_bytes = static_cast<std::size_t>(patch.width) * 4;
  if (row_bytes * patch.height >= current.size()) return std::nullopt;
  frame.reserve(row_bytes * patch.height);
  for (std::uint32_t y = top; y < bottom; ++y) {
    const auto offset = static_cast<std::size_t>(y) * stride + left * 4;
    frame.insert(frame.end(), current.begin() + offset, current.begin() + offset + row_bytes);
  }
  return patch;
}

class ServerSession final : public std::enable_shared_from_this<ServerSession> {
public:
  ServerSession(std::uint64_t id, OffscreenSession session, RenderOptions options,
                TaskScope scope, std::shared_ptr<Channel> channel, bool shared_frames)
      : id_(id), session_(std::move(session)), options_(std::move(options)), tasks_(std::move(scope)),
        channel_(std::move(channel)), shared_frames_(shared_frames) {}

  void Start() {
    if (options_.text_input) {
      text_ = std::make_shared<TextEndpoint>([weak = weak_from_this()] {
        if (auto self = weak.lock()) self->ScheduleText(true);
      });
      UpdateTextEndpoint();
    }
    SetFrameCallback(true);
    ScheduleFrame();
  }

  void Receive(Message kind, Decoder& decoder) {
    switch (kind) {
      case Message::Viewport: {
        Viewport viewport;
        decoder(viewport);
        decoder.Finish();
        SetViewport(std::move(viewport));
        break;
      }
      case Message::Visible: {
        bool visible;
        decoder(visible);
        decoder.Finish();
        SetVisible(visible);
        break;
      }
      case Message::RequestFrame:
        decoder.Finish();
        requested_ = true;
        ScheduleFrame();
        break;
      case Message::FrameAccepted: {
        std::uint64_t frame_id;
        decoder(frame_id);
        decoder.Finish();
        if (!waiting_for_ || frame_id != waiting_for_) throw ProtocolError("Invalid render frame acknowledgment");
        waiting_for_ = 0;
        shared_in_flight_ = false;
        auto pixels = std::exchange(sent_pixels_, {});
        baseline_ = options_.damage_updates ? std::move(pixels) : PixelBaseline{};
        ScheduleFrame();
        break;
      }
      case Message::FrameRejected: {
        std::uint64_t frame_id;
        decoder(frame_id);
        decoder.Finish();
        RetrySharedFrame(frame_id);
        break;
      }
      case Message::Input:
        Input(decoder);
        break;
      case Message::InputFocus: {
        bool focused;
        decoder(focused);
        decoder.Finish();
        if (std::exchange(input_focused_, focused) != focused) {
          if (!focused) CancelPointers();
          UpdateTextEndpoint();
        }
        break;
      }
      case Message::TextEdit:
        EditText(decoder);
        break;
      default:
        throw ProtocolError("Unexpected message from render client");
    }
  }

  void Close() noexcept {
    if (std::exchange(closed_, true)) return;
    frame_task_.Cancel();
    try {
      SetFrameCallback(false);
      CancelPointers();
      if (text_) session_->SetPlatformTextInput(nullptr);
    } catch (...) {
    }
    // Frames may retain this object while an encoding task drains. Retire its UI now.
    session_.reset();
    text_.reset();
  }

private:
  void SetFrameCallback(bool enabled) {
    if (enabled && options_.live) {
      session_->SetFrameCallback([weak = weak_from_this()] {
        if (auto self = weak.lock()) {
          self->dirty_ = true;
          self->ScheduleFrame();
        }
      });
    } else {
      session_->SetFrameCallback({});
    }
  }

  void SetViewport(Viewport viewport) {
    if (!ValidViewport(viewport)) {
      Fail({RenderErrorCode::InvalidConfiguration, "Viewport exceeds the render budget"});
      return;
    }
    if (viewport == options_.viewport) return;
    ++configuration_generation_;
    if (viewport.size != options_.viewport.size) {
      CancelPointers();
      session_->Resize(viewport.size);
      ++viewport_revision_;
    }
    options_.viewport = std::move(viewport);
    dirty_ = true;
    if (!options_.live) requested_ = true;
    ScheduleFrame();
  }

  void SetVisible(bool visible) {
    if (std::exchange(visible_, visible) == visible) return;
    SetFrameCallback(visible);
    if (visible) {
      dirty_ = true;
      ScheduleFrame();
    } else {
      CancelPointers();
    }
    UpdateTextEndpoint();
  }

  void UpdateTextEndpoint() {
    if (text_) session_->SetPlatformTextInput(visible_ && input_focused_ ? text_ : nullptr);
  }

  void ScheduleFrame() {
    if (closed_ || !visible_ || encoding_ || waiting_for_ || !(requested_ || (dirty_ && options_.live))) return;
    encoding_ = true;
    frame_task_ = tasks_.Launch(ProduceFrame(shared_from_this()));
  }

  static Task<void> ProduceFrame(std::shared_ptr<ServerSession> self) {
    self->requested_ = false;
    self->dirty_ = false;
    try {
      if (!self->closed_ && self->visible_) co_await self->ProduceFrameOnce();
    } catch (const std::exception& error) {
      if (!self->closed_) self->Fail({RenderErrorCode::RenderFailure, error.what()});
    }
    self->encoding_ = false;
    self->ScheduleFrame();
  }

  Task<void> ProduceFrameOnce() {
    const auto viewport = options_.viewport;
    const auto generation = configuration_generation_;
    RemoteFrameInfo info{
        .id = ++frame_id_,
        .viewport_revision = viewport_revision_,
        .viewport = viewport.size,
        .pixel_scale = viewport.pixel_scale,
        .format = options_.preferred_format,
    };
    if (info.format == FrameFormat::DrawingCommands) {
      std::optional<Bytes> commands;
      session_->WithFrame([&](const RenderFrame& frame) { commands = EncodeDrawingCommands(frame); });
      if (commands) {
        info.pixel_width = PixelExtent(viewport.size.width, viewport.pixel_scale);
        info.pixel_height = PixelExtent(viewport.size.height, viewport.pixel_scale);
        channel_->SendFrame(id_, info, std::move(*commands), {});
        MarkPublished(info);
        co_return;
      }
      // The public session can rasterize the complete scene when an operation needs producer-side painting.
      info.format = FrameFormat::Rgba8;
    }

    auto image = session_->RenderBitmap(viewport.pixel_scale);
    if (!image.Succeeded()) {
      const auto code = image.Error() == SnapshotError::UnsupportedContent
          ? RenderErrorCode::UnsupportedContent : RenderErrorCode::RenderFailure;
      Fail({code, "Could not capture the complete offscreen frame"});
      co_return;
    }
    auto bitmap = std::move(image).Value();
    info.pixel_width = bitmap.PixelWidth();
    info.pixel_height = bitmap.PixelHeight();
    if (info.format == FrameFormat::Png) {
      auto bytes = co_await bitmap.EncodeAsync();
      if (closed_ || !visible_ || generation != configuration_generation_) co_return;
      channel_->SendFrame(id_, info, std::move(bytes), {});
    } else {
      SendPixels(info, std::move(bitmap));
    }
    MarkPublished(info);
  }

  static std::uint32_t PixelExtent(float size, float scale) {
    return static_cast<std::uint32_t>(std::ceil(static_cast<double>(size) * scale));
  }

  void SendPixels(const RemoteFrameInfo& info, Bitmap bitmap) {
    if (shared_frames_ && CopyToSharedSlot(bitmap.Pixels())) {
      channel_->SendSharedFrame(id_, info, shared_slot_->Handle());
      sent_pixels_ = {info, std::move(bitmap)};
      shared_in_flight_ = true;
      return;
    }
    shared_frames_ = false;
    shared_slot_.reset();
    SendStreamPixels(info, bitmap, options_.damage_updates);
    if (options_.damage_updates) sent_pixels_ = {info, std::move(bitmap)};
  }

  bool CopyToSharedSlot(std::span<const std::byte> pixels) {
    if (shared_slot_ && shared_slot_->Write(pixels)) return true;
    try {
      shared_slot_ = SharedFrameBuffer::Create(pixels.size());
      return shared_slot_ && shared_slot_->Write(pixels);
    } catch (const std::exception&) {
      return false;
    }
  }

  void SendStreamPixels(const RemoteFrameInfo& info, const Bitmap& bitmap, bool allow_patch) {
    Bytes data;
    std::optional<PixelPatch> patch;
    if (allow_patch) patch = EncodeDamage(baseline_, info, bitmap, data);
    if (!patch) {
      const auto pixels = bitmap.Pixels();
      data.assign(pixels.begin(), pixels.end());
    }
    channel_->SendFrame(id_, info, std::move(data), patch);
  }

  void RetrySharedFrame(std::uint64_t frame_id) {
    if (!shared_in_flight_ || frame_id != waiting_for_) throw ProtocolError("Invalid shared frame rejection");
    shared_in_flight_ = false;
    shared_frames_ = false;
    shared_slot_.reset();
    SendStreamPixels(sent_pixels_.info, sent_pixels_.bitmap, false);
  }

  void MarkPublished(const RemoteFrameInfo& info) {
    waiting_for_ = info.id;
    published_viewport_ = info.viewport_revision;
  }

  void Input(Decoder& decoder) {
    InputResult result;
    std::uint64_t viewport;
    InputEvent input;
    decoder(result.sequence, viewport, input);
    decoder.Finish();
    AcceptSequence(result.sequence);
    if (visible_ && viewport == viewport_revision_ && viewport == published_viewport_) {
      result.dispatched = true;
      if (const auto* pointer = std::get_if<PointerEvent>(&input)) {
        result.handled = Pointer(*pointer);
        result.dispatched = result.handled;
      } else if (const auto* scroll = std::get_if<ScrollInputEvent>(&input)) {
        if (scroll->kind > ScrollInputKind::Momentum || scroll->phase > ScrollPhase::Cancel) {
          throw ProtocolError("Invalid render scroll event");
        }
        if (Contains(scroll->position)) result.consumed_scroll = session_->SendScrollInput(*scroll);
      } else if (input_focused_) {
        const auto& key = std::get<KeyEvent>(input);
        if (key.type > KeyEventType::Up || key.key > Key::NumpadClear || key.text.size() > 4096) {
          throw ProtocolError("Invalid render key event");
        }
        result.handled = session_->SendKeyEvent(key);
      } else {
        result.dispatched = false;
      }
      if (options_.live) {
        dirty_ = true;
        ScheduleFrame();
      }
    }
    channel_->Send(Message::InputResult, id_, result);
  }

  bool Contains(Point position) const {
    const auto size = options_.viewport.size;
    return Rect{0, 0, size.width, size.height}.Contains(position);
  }

  bool Pointer(const PointerEvent& event) {
    if (event.type > PointerEventType::Cancel || event.device_kind > PointerDeviceKind::Trackpad ||
        static_cast<std::uint32_t>(event.pressed_buttons | event.changed_button) > 31) {
      throw ProtocolError("Invalid render pointer event");
    }
    const auto existing = pointers_.find(event.pointer_id);
    if (existing == pointers_.end()) {
      if (!Contains(event.position)) return false;
      if (event.type != PointerEventType::Down && event.type != PointerEventType::Move) return false;
      if (event.type == PointerEventType::Down && pointers_.size() >= 32) return false;
    }
    session_->SendPointerEvent(event);
    if (event.type == PointerEventType::Cancel ||
        (event.type == PointerEventType::Up && event.pressed_buttons == PointerButton::None)) {
      pointers_.erase(event.pointer_id);
    } else if (existing != pointers_.end() || event.type == PointerEventType::Down) {
      pointers_.insert_or_assign(event.pointer_id, event);
    }
    return true;
  }

  void CancelPointers() {
    auto pointers = std::exchange(pointers_, {});
    for (auto& [id, event] : pointers) {
      event.type = PointerEventType::Cancel;
      event.pressed_buttons = PointerButton::None;
      event.changed_button = PointerButton::None;
      session_->SendPointerEvent(event);
    }
  }

  void AcceptSequence(std::uint64_t sequence) {
    if (sequence == 0 || sequence <= input_sequence_) throw ProtocolError("Out-of-order render input");
    input_sequence_ = sequence;
  }

  void EditText(Decoder& decoder) {
    RemoteTextResult result;
    TextInputCommandBatch batch;
    decoder(result.sequence, batch);
    decoder.Finish();
    AcceptSequence(result.sequence);
    result.session_id = batch.session_id;
    result.result = visible_ && text_ ? session_->SendTextInputCommands(batch)
                                     : TextInputApplyResult{TextInputResultCode::SessionMismatch};
    channel_->Send(Message::TextResult, id_, result);
    ScheduleText();
  }

  void ScheduleText(bool geometry_changed = false) {
    if (closed_) return;
    if (geometry_changed && text_ && text_->current) text_->current->viewport_revision = viewport_revision_;
    if (std::exchange(text_pending_, true)) return;
    tasks_.Post([weak = weak_from_this()] {
      if (auto self = weak.lock(); self && !self->closed_) self->PublishText();
    });
  }

  void PublishText() {
    text_pending_ = false;
    if (!text_) return;
    try {
      auto snapshot = text_->current;
      if (snapshot) {
        const auto session_id = snapshot->state.session_id;
        snapshot->context = session_->QueryTextInputContext(session_id, 0, 0);
        if (snapshot->configuration.secure) {
          snapshot->context.text.clear();
        } else {
          const auto start = snapshot->context.total_length <= 4096
              ? 0 : std::max<TextOffset>(0, snapshot->state.selection.active - 2048);
          snapshot->context = session_->QueryTextInputContext(session_id, start, 4096);
        }
      }
      channel_->Send(Message::Text, id_, std::move(snapshot));
    } catch (const std::exception& error) {
      Fail({RenderErrorCode::RenderFailure, error.what()});
    }
  }

  void Fail(RenderError error) {
    if (error.message.size() > 4096) error.message.resize(4096);
    channel_->Send(Message::Error, id_, std::move(error));
  }

  std::uint64_t id_;
  std::optional<OffscreenSession> session_;
  RenderOptions options_;
  TaskScope tasks_;
  std::shared_ptr<Channel> channel_;
  std::shared_ptr<TextEndpoint> text_;
  TaskHandle frame_task_;
  PixelBaseline baseline_;
  PixelBaseline sent_pixels_;
  std::unique_ptr<SharedFrameBuffer> shared_slot_;
  std::map<std::int64_t, PointerEvent> pointers_;
  std::uint64_t frame_id_ = 0;
  std::uint64_t viewport_revision_ = 1;
  std::uint64_t configuration_generation_ = 0;
  std::uint64_t published_viewport_ = 0;
  std::uint64_t waiting_for_ = 0;
  std::uint64_t input_sequence_ = 0;
  bool shared_frames_ = false;
  bool shared_in_flight_ = false;
  bool input_focused_ = true;
  bool dirty_ = true;
  bool requested_ = true;
  bool visible_ = true;
  bool encoding_ = false;
  bool text_pending_ = false;
  bool closed_ = false;
};

} // namespace

class ServerConnection final : public std::enable_shared_from_this<ServerConnection> {
public:
  ServerConnection(ApplicationHandle application, RenderServer::EntryResolver entry_resolver, TaskScope tasks,
                   std::shared_ptr<Channel> channel, std::function<void()> closed)
      : application_(std::move(application)), entry_resolver_(std::move(entry_resolver)), tasks_(std::move(tasks)),
        channel_(std::move(channel)), closed_callback_(std::move(closed)) {}

  void Start() {
    channel_->Start([weak = weak_from_this()](auto kind, auto id, Decoder& decoder, auto handle) {
      if (handle) throw ProtocolError("Unexpected descriptor from the render client");
      if (auto self = weak.lock()) self->Receive(kind, id, decoder);
    }, [weak = weak_from_this()](RenderError) {
      if (auto self = weak.lock()) self->Close();
    });
    channel_->Send(Message::Hello, 0, protocol_version, channel_->SupportsSharedFrames());
  }

  void Close() noexcept {
    if (std::exchange(closed_, true)) return;
    auto sessions = std::move(sessions_);
    for (auto& [id, session] : sessions) session->Close();
    channel_->Stop();
    entry_resolver_ = {};
    try {
      if (auto callback = std::exchange(closed_callback_, {})) callback();
    } catch (...) {
    }
  }

private:
  void Receive(Message kind, std::uint64_t id, Decoder& decoder) {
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
    if (!ready_ || id == 0) throw ProtocolError("Invalid render session");
    if (kind == Message::Open) {
      if (id <= last_session_id_) throw ProtocolError("Render session identifier was reused");
      last_session_id_ = id;
      Open(id, decoder);
    } else if (id > last_session_id_) {
      throw ProtocolError("Unknown render session");
    } else if (auto found = sessions_.find(id); found != sessions_.end()) {
      if (kind == Message::Close) {
        decoder.Finish();
        auto session = std::move(found->second);
        sessions_.erase(found);
        session->Close();
        channel_->Send(Message::Closed, id);
      } else {
        auto session = found->second;
        session->Receive(kind, decoder);
      }
    }
  }

  void Open(std::uint64_t id, Decoder& decoder) {
    std::string entry_id;
    RenderOptions options;
    decoder(entry_id, options);
    decoder.Finish();
    if (entry_id.empty() || entry_id.size() > 4096 || !ValidViewport(options.viewport) ||
        options.preferred_format > FrameFormat::DrawingCommands || sessions_.size() >= max_sessions) {
      Refuse(id, {RenderErrorCode::InvalidConfiguration, "Invalid remote render options"});
      return;
    }
    try {
      auto factory = entry_resolver_(entry_id);
      if (!factory) {
        Refuse(id, {RenderErrorCode::EntryNotFound, "Remote render entry is not registered"});
        return;
      }
      auto window = application_.CreateOffscreenSession(std::move(factory), options.viewport.size,
                                                       options.resource_configuration);
      auto session = std::make_shared<ServerSession>(id, std::move(window), std::move(options), tasks_, channel_,
                                                     shared_frames_);
      session->Start();
      sessions_.emplace(id, std::move(session));
    } catch (const std::exception& error) {
      Refuse(id, {RenderErrorCode::RenderFailure, std::string(error.what()).substr(0, 4096)});
    }
  }

  void Refuse(std::uint64_t id, RenderError error) {
    channel_->Send(Message::Error, id, std::move(error));
    channel_->Send(Message::Closed, id);
  }

  ApplicationHandle application_;
  RenderServer::EntryResolver entry_resolver_;
  TaskScope tasks_;
  std::shared_ptr<Channel> channel_;
  std::function<void()> closed_callback_;
  std::map<std::uint64_t, std::shared_ptr<ServerSession>> sessions_;
  std::uint64_t last_session_id_ = 0;
  bool ready_ = false;
  bool shared_frames_ = false;
  bool closed_ = false;
};

} // namespace huxerui::remote_render::detail

namespace huxerui::remote_render {

RenderServer RenderServer::Attach(ApplicationHandle application, EntryResolver entry_resolver, RenderStreams streams,
                                  std::function<void()> closed) {
  if (!entry_resolver) throw std::invalid_argument("A render server requires an entry resolver");
  auto tasks = UseApplicationTaskScope();
  auto channel = std::make_shared<detail::Channel>(tasks, std::move(streams));
  auto connection = std::make_shared<detail::ServerConnection>(std::move(application), std::move(entry_resolver),
                                                              std::move(tasks), std::move(channel), std::move(closed));
  connection->Start();
  return RenderServer(std::move(connection));
}

RenderServer::RenderServer(std::shared_ptr<detail::ServerConnection> connection) : connection_(std::move(connection)) {}

RenderServer::RenderServer(RenderServer&&) noexcept = default;

RenderServer& RenderServer::operator=(RenderServer&& other) noexcept {
  if (this != &other) {
    Close();
    connection_ = std::move(other.connection_);
  }
  return *this;
}

RenderServer::~RenderServer() {
  Close();
}

void RenderServer::Close() noexcept {
  if (auto connection = std::exchange(connection_, {})) connection->Close();
}

} // namespace huxerui::remote_render
