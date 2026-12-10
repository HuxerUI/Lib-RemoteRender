#pragma once

/// @file
/// @brief Hosts and displays HuxerUI components over an owned duplex byte transport.

#include <huxerui/app.h>
#include <huxerui/stream.h>

#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>

namespace huxerui::remote_render {

namespace detail {
class ClientConnection;
class ClientSession;
class ServerConnection;
class SharedFrameTransport;
}

/// @brief Portable failures reported by a connection or session.
enum class RenderErrorCode {
  /// The configured transport closed or an I/O operation failed.
  Disconnected,
  /// The peer advertised an incompatible protocol or sent malformed data.
  ProtocolError,
  /// The server has no component registered for the requested identifier.
  EntryNotFound,
  /// The configuration exceeds the supported range or connection budget.
  InvalidConfiguration,
  /// The selected commit cannot be rendered with its complete content.
  UnsupportedContent,
  /// The platform renderer, codec, or component failed.
  RenderFailure,
};

/// @brief Error category and optional diagnostic suitable for a preview UI.
struct RenderError {
  /// Stable error category for programmatic handling.
  RenderErrorCode code = RenderErrorCode::RenderFailure;
  /// Optional diagnostic for logs or the preview UI.
  std::string message;
};

/// @brief Requested or delivered representation of a rendered frame.
enum class FrameFormat {
  /// Lossless encoded pixels, suitable for displaying without HuxerUI.
  Png,
  /// Tightly packed top-down straight-alpha sRGB RGBA8.
  Rgba8,
  /// Replayable drawing commands. Unsupported commits fall back to RGBA8.
  DrawingCommands,
};

/// @brief Logical layout size and output scale for a mounted component.
struct Viewport {
  /// Positive logical width and height in HuxerUI units.
  Size size{320.0F, 240.0F};
  /// Output pixels per logical unit. This does not change layout.
  float pixel_scale = 1.0F;
  bool operator==(const Viewport&) const = default;
};

/// @brief One endpoint of an established duplex byte connection with optional local shared-frame support.
///
/// Pass the two endpoints of one connection to RenderClient::Connect() and RenderServer::Attach(), respectively.
/// The transport preserves byte order in each direction and reports when its peer closes.
struct RenderStreams {
  /// Ordered bytes received from this endpoint's peer.
  AsyncInputStream input;
  /// Ordered bytes sent to this endpoint's peer.
  AsyncOutputStream output;
  /// Optional shared-frame capability supplied by a transport adapter. Keep it when moving streams returned by the
  /// local transport helpers. Leave it empty for caller-provided byte streams. Both peers must support it to use
  /// shared memory. If allocation or mapping fails, RGBA8 delivery continues through the byte stream.
  std::shared_ptr<detail::SharedFrameTransport> shared_frames{};
};

/// @brief Configuration supplied when opening an independent mounted tree.
struct RenderOptions {
  /// Initial layout and output conditions.
  Viewport viewport{};
  /// Optional locale and resource density for the lifetime of this mounted tree.
  std::optional<ResourceConfiguration> resource_configuration;
  /// Preferred frame representation, subject to content support.
  FrameFormat preferred_format = FrameFormat::Rgba8;
  /// Publishes due frames while visible. An on-demand session publishes the initial frame and responds to RequestFrame().
  bool live = true;
  /// Publish text input notifications and accept edits for the active editor.
  bool text_input = true;
  /// Enables lossless byte-stream patches when the receiver has acknowledged an RGBA8 baseline.
  bool damage_updates = true;
};

/// @brief Indicates how the producer delivered a complete output frame.
enum class FrameTransfer {
  /// The byte channel delivered the frame, possibly as a pixel patch.
  ByteStream,
  /// The receiver copied RGBA8 pixels from a platform shared mapping.
  SharedMemory,
};

/// @brief Identifies a complete output frame and the layout against which it was produced.
struct RemoteFrameInfo {
  /// Nonzero output identifier, increasing within the session.
  std::uint64_t id = 0;
  /// Layout viewport version used by subsequent input.
  std::uint64_t viewport_revision = 0;
  /// Logical viewport used for layout and input.
  Size viewport{};
  /// Output pixels per producer logical unit.
  float pixel_scale = 1.0F;
  /// Width of the complete output in pixels.
  std::uint32_t pixel_width = 0;
  /// Height of the complete output in pixels.
  std::uint32_t pixel_height = 0;
  /// Actual frame representation supplied by the server.
  FrameFormat format = FrameFormat::Rgba8;
  /// Actual transfer used for this frame.
  FrameTransfer transfer = FrameTransfer::ByteStream;
};

/// @brief Owned frame output. The data representation is selected by info.format.
class RemoteFrame final {
public:
  /// Metadata for the complete frame, including the transfer that delivered it.
  RemoteFrameInfo info;

  /// @return A view of frame-owned bytes in the advertised representation. RGBA8 always exposes the complete image.
  std::span<const std::byte> Data() const noexcept;

  /// Returns the stored bitmap, decodes PNG data, or rasterizes drawing commands with HuxerUI's painter.
  /// @return A lazy task retaining the data required to produce the bitmap.
  /// @throws std::runtime_error On awaiting the task if the image cannot be decoded or rasterized.
  /// @throws std::invalid_argument On awaiting the task if the metadata, image size, or representation is invalid.
  /// @throws std::logic_error On awaiting the task if an RGBA8 frame has no pixel storage.
  Task<Bitmap> ToBitmapAsync() const;

private:
  Bytes encoded_;
  Bitmap pixels_;
  friend class detail::ClientSession;
};

/// @brief Acknowledgment of one ordered input event.
struct InputResult {
  /// Sequence returned by the input submission method.
  std::uint64_t sequence = 0;
  /// True if the producer dispatched the event against the matching viewport and session.
  bool dispatched = false;
  /// True if the producer handled the pointer, scroll, or key event.
  bool handled = false;
  /// Scroll offset consumed by the remote scroll chain, in producer logical units.
  Point consumed_scroll{};
};

/// @brief State of the editor currently connected to the producer's text-input endpoint.
struct RemoteTextInput {
  /// Viewport version used for the reported caret and range geometry.
  std::uint64_t viewport_revision = 0;
  /// Input traits requested by the active editor.
  TextInputConfiguration configuration;
  /// Active editor session and selection or composition state.
  TextInputState state;
  /// Editor geometry in producer logical coordinates.
  TextInputGeometry geometry;
  /// Bounded authorized context. Secure editors provide no surrounding text.
  TextInputContext context;
  /// Requested software keyboard visibility, when the producer provided a request.
  std::optional<bool> keyboard_visible;
};

/// @brief Completion of a forwarded text input batch.
struct RemoteTextResult {
  /// Sequence returned by SendTextInputCommands().
  std::uint64_t sequence = 0;
  /// Producer editor session associated with the command batch.
  TextInputSessionId session_id = 0;
  /// Result reported by the producer's text input endpoint.
  TextInputApplyResult result;
};

/// @brief Application-thread notification handlers for one receiving session.
struct RenderEvents {
  /// Receives an owned complete frame. Keep it to retain its contents.
  std::function<void(std::shared_ptr<const RemoteFrame>)> frame;
  /// Receives acknowledgments in event order.
  std::function<void(InputResult)> input_result;
  /// Receives the current text-input snapshot, or an empty value when the editor disconnects.
  std::function<void(std::optional<RemoteTextInput>)> text_input;
  /// Receives the authoritative result of the preceding edit.
  std::function<void(RemoteTextResult)> text_result;
  /// Receives an operational diagnostic. A recoverable frame failure can be followed by another frame.
  std::function<void(RenderError)> error;
  /// Receives one final notification when the session closes.
  std::function<void()> closed;
};

/// @brief Move-only registration that detaches a session's event handlers when destroyed.
class RenderSubscription final {
public:
  RenderSubscription() noexcept = default;
  RenderSubscription(const RenderSubscription&) = delete;
  RenderSubscription& operator=(const RenderSubscription&) = delete;
  RenderSubscription(RenderSubscription&&) noexcept;
  RenderSubscription& operator=(RenderSubscription&&) noexcept;
  ~RenderSubscription();

  /// Removes the associated handlers. Call on the application's thread.
  void Reset() noexcept;

private:
  explicit RenderSubscription(std::function<void()> cancel);

  std::function<void()> cancel_;
  friend class RenderSession;
};

/// @brief Copyable receiver handle for one remotely mounted HuxerUI component.
///
/// Operate on the application thread. Releasing the last handle closes the session.
/// The owning RenderClient must remain alive through the session.
class RenderSession final {
public:
  RenderSession() noexcept;
  RenderSession(const RenderSession&) noexcept;
  RenderSession& operator=(const RenderSession&) noexcept;
  RenderSession(RenderSession&&) noexcept;
  RenderSession& operator=(RenderSession&&) noexcept;
  ~RenderSession();

  /// Registers application-thread handlers until the returned subscription is released.
  /// @param events Owned callbacks. Delivered events may outlive the caller's local variables.
  /// @return A move-only subscription. An already closed session returns an empty registration.
  RenderSubscription Subscribe(RenderEvents events) const;

  /// Updates the logical viewport and export density without replacing the mounted tree.
  /// @param viewport New logical size and pixel scale within protocol bounds.
  /// @throws std::invalid_argument For a nonfinite, nonpositive, or oversized viewport.
  void SetViewport(Viewport viewport) const;

  /// Enables or pauses automatic frame publication and input.
  /// @param visible True to resume publication. Hiding cancels pointer sequences and suspends text input.
  void SetVisible(bool visible) const;

  /// Requests a complete frame even when the session is in on-demand mode.
  void RequestFrame() const;

  /// Forwards a pointer event against the displayed viewport.
  /// @param viewport_revision The revision supplied by the displayed frame.
  /// @param event Pointer event positioned in the producer viewport's logical coordinates.
  /// @return A nonzero sequence for correlating the response, or zero when the session is closed.
  std::uint64_t SendPointerEvent(std::uint64_t viewport_revision, PointerEvent event) const;

  /// Forwards a scroll event against the displayed viewport.
  /// @param viewport_revision The revision supplied by the displayed frame.
  /// @param event Scroll position and deltas in the producer viewport's logical units.
  /// @return A nonzero sequence for correlating the response, or zero when the session is closed.
  std::uint64_t SendScrollEvent(std::uint64_t viewport_revision, ScrollInputEvent event) const;

  /// Queues a key event for dispatch while the receiver has keyboard focus.
  /// @param viewport_revision The revision supplied by the displayed frame.
  /// @param event Key event including its modifiers and optional text.
  /// @return A nonzero sequence for correlating the response, or zero when the session is closed.
  std::uint64_t SendKeyEvent(std::uint64_t viewport_revision, KeyEvent event) const;

  /// Sets whether the receiver has keyboard focus for this session.
  /// @param focused True to enable text input. False ends text input and cancels active contacts.
  void SetInputFocus(bool focused) const;

  /// Forwards an ordered edit batch to the producer's active text session.
  /// @param batch Commands with the producer's session identity and absolute UTF-16 offsets.
  /// @return A nonzero sequence for correlating the response, or zero when the session is closed.
  std::uint64_t SendTextInputCommands(TextInputCommandBatch batch) const;

  /// Discards the receiver's state and retires the producer session. Repeated calls are harmless.
  void Close() const noexcept;

  /// @return True while the local handle can submit work.
  bool IsOpen() const noexcept;

  /// @return Most recently received complete frame, or an empty value before first output or after retirement.
  std::shared_ptr<const RemoteFrame> LatestFrame() const noexcept;

  /// @param other Receiver handle to compare against.
  /// @return True if both handles identify the same session or both are empty.
  bool operator==(const RenderSession& other) const noexcept;

private:
  explicit RenderSession(std::shared_ptr<detail::ClientSession> session);
  std::shared_ptr<detail::ClientSession> session_;
  friend class RenderClient;
};

/// @brief Owns the client side of one duplex render connection and manages its sessions.
class RenderClient final {
public:
  /// Starts protocol negotiation over an established connection on the current application's thread.
  /// @param streams Connected client endpoint and any shared-frame capability. Ownership transfers to the client.
  /// @return An owning client that retains the transport until shutdown.
  static RenderClient Connect(RenderStreams streams);

  RenderClient(const RenderClient&) = delete;
  RenderClient& operator=(const RenderClient&) = delete;
  RenderClient(RenderClient&&) noexcept;
  RenderClient& operator=(RenderClient&&) noexcept;
  ~RenderClient();

  /// Opens an independent remote tree. Opening completes asynchronously through the event handlers.
  /// @param entry_id Stable UTF-8 identifier of the component factory selected by the server.
  /// @param options Initial viewport, frame delivery, and feature configuration.
  /// @return A receiver handle. Subscribe before returning control to the application's event loop.
  /// @throws std::invalid_argument If the entry ID or render options fail local validation.
  /// @throws std::logic_error If the client is closed or reached the connection's session limit.
  RenderSession OpenSession(std::string entry_id, RenderOptions options = {});

  /// Closes the transport and retires all receiver handles.
  void Close() noexcept;

private:
  explicit RenderClient(std::shared_ptr<detail::ClientConnection> connection);
  std::shared_ptr<detail::ClientConnection> connection_;
};

/// @brief Serves one duplex render connection by mounting components, handling input, and publishing frames.
class RenderServer final {
public:
  /// Maps a component entry ID to its view factory on the server application's thread.
  /// Return an empty factory for an unknown ID.
  using EntryResolver = std::function<ViewFactory(std::string_view)>;

  /// Starts serving an established connection on the server application's thread.
  /// @param application Live application used to mount all accepted entries.
  /// @param entry_resolver Entry resolver retained until the server closes.
  /// @param streams Connected server endpoint and any shared-frame capability. Ownership transfers to the server.
  /// @param closed Optional application-thread callback invoked once when the server disconnects or closes.
  /// @return An owning server that retains the transport until shutdown.
  /// @throws std::invalid_argument If entry_resolver is empty.
  static RenderServer Attach(ApplicationHandle application, EntryResolver entry_resolver, RenderStreams streams,
                             std::function<void()> closed = {});

  RenderServer(const RenderServer&) = delete;
  RenderServer& operator=(const RenderServer&) = delete;
  RenderServer(RenderServer&&) noexcept;
  RenderServer& operator=(RenderServer&&) noexcept;
  ~RenderServer();

  /// Cancels input and retires all mounted trees before closing the transport.
  void Close() noexcept;

private:
  explicit RenderServer(std::shared_ptr<detail::ServerConnection> connection);
  std::shared_ptr<detail::ServerConnection> connection_;
};

/// @brief Options for embedding a receiving session in a HuxerUI host.
struct RemoteViewOptions {
  /// Output pixels per logical unit when resize_to_fit sends the host's measured size.
  float pixel_scale = 1.0F;
  /// True to send the host's measured size to the producer.
  bool resize_to_fit = true;
  /// Optional host handler for the remaining scroll delta in host logical units.
  std::function<void(Point)> remaining_scroll;
};

/// @brief Displays the latest frame and forwards pointer, wheel, keyboard, and text input.
/// @param session Receiver handle retained by the mounted view.
/// @param options Sizing and scroll handoff settings.
/// @return A HuxerUI view suitable for ordinary composition.
View RemoteView(RenderSession session, RemoteViewOptions options = {});

} // namespace huxerui::remote_render
