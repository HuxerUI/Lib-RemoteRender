#include "drawing_commands.h"
#include "protocol.h"
#include "remote_editor.h"

#include <huxerui/huxerui.h>

#include <algorithm>
#include <map>
#include <unordered_set>

namespace huxerui::remote_render {
namespace {

class RemoteViewExtension;

struct ViewBinding {
  std::function<void(PaintContext&, Size)> paint;
  std::function<bool(const ScrollInputEvent&)> forward;
};

struct RemoteViewModifier {
  using Extension = RemoteViewExtension;
  RenderSession session;
  RemoteViewOptions options;
  std::shared_ptr<ViewBinding> binding;
};

Rect FitFrame(Rect area, Size viewport) {
  const float scale = std::min(area.width / viewport.width, area.height / viewport.height);
  const Size fitted{viewport.width * scale, viewport.height * scale};
  return {area.x + (area.width - fitted.width) / 2, area.y + (area.height - fitted.height) / 2,
          fitted.width, fitted.height};
}

bool NeedsPlatformTextInput(const KeyEvent& event) {
  if (event.type != KeyEventType::Down || !event.text.empty()) return false;
  const auto key = event.key;
  return key == Key::Unknown || key == Key::Space ||
      (key >= Key::A && key <= Key::IntlYen) ||
      (key >= Key::Numpad0 && key <= Key::NumpadComma && key != Key::NumpadEnter);
}

class RemoteViewExtension final : public NodeExtension {
public:
  RemoteViewExtension(ViewNode& node, const RemoteViewModifier& modifier)
      : tasks_(UseApplicationTaskScope()), lifetime_(std::make_shared<Lifetime>(Lifetime{this})) {
    Update(node, modifier);
  }

  ~RemoteViewExtension() override {
    lifetime_->owner = nullptr;
    RetireBinding();
  }

  void Update(ViewNode& node, const RemoteViewModifier& modifier) {
    const auto weak = std::weak_ptr(lifetime_);
    modifier.binding->paint = [weak](PaintContext& paint, Size size) {
      if (auto state = weak.lock(); state && state->owner) state->owner->Paint(paint, size);
    };
    modifier.binding->forward = [weak, target = &node](const ScrollInputEvent& event) {
      if (auto state = weak.lock(); state && state->owner) return state->owner->Scroll(*target, event);
      return false;
    };
    if (options_.pixel_scale != modifier.options.pixel_scale ||
        options_.resize_to_fit != modifier.options.resize_to_fit) {
      last_size_.reset();
    }
    options_ = modifier.options;
    requested_session_ = modifier.session;
  }

  PaintInvalidation PrepareGeometry(ViewNode& node, TextMeasurer&) override {
    const bool changed_session = BindSession();
    const auto previous = std::exchange(area_, node.ContentBounds());
    const Size size{area_.width, area_.height};
    if (options_.resize_to_fit && last_size_ != size) {
      const Viewport viewport{.size = size, .pixel_scale = options_.pixel_scale};
      if (detail::ValidViewport(viewport)) {
        last_size_ = size;
        const auto session = session_;
        tasks_.Post([session, viewport] { session.SetViewport(viewport); });
      }
    }
    if (presented_ && editor_) {
      editor_->SetPlacement(FitFrame(area_, presented_->info.viewport), presented_->info.viewport,
                            presented_->info.viewport_revision);
    }
    return !changed_session && area_ == previous ? PaintInvalidation::None : PaintInvalidation::Content;
  }

  void Paint(PaintContext& paint, Size size) const {
    if (!presented_ || size.width <= 0 || size.height <= 0) return;
    const auto viewport = presented_->info.viewport;
    const auto placement = FitFrame({0, 0, size.width, size.height}, viewport);
    if (drawing_) {
      paint.PushClip(placement);
      paint.PushTransform({.m11 = placement.width / viewport.width, .m22 = placement.height / viewport.height,
                           .translate_x = placement.x, .translate_y = placement.y});
      detail::ReplayDrawingCommands(*drawing_, paint);
      paint.PopTransform();
      paint.PopClip();
    } else if (bitmap_.HasValue()) {
      paint.DrawImage(bitmap_, placement);
    }
  }

  void OnFocusChanged(ViewNode&, bool focused, bool) override {
    focused_ = focused;
    if (!focused) contacts_.clear();
    session_.SetInputFocus(focused);
  }

  bool OnKey(ViewNode&, const KeyEvent& event) override {
    if (!focused_ || !presented_ || event.modifiers.meta || event.modifiers.control) return false;
    if (event.key == Key::Tab) return false;
    // The platform input context must interpret text-producing keys before an editor can apply them.
    if (editor_ && editor_->IsActive() && NeedsPlatformTextInput(event)) return false;
    return session_.SendKeyEvent(presented_->info.viewport_revision, event) != 0;
  }

  std::shared_ptr<TextInputClient> GetTextInputClient() noexcept override {
    if (editor_ && editor_->IsActive()) return editor_;
    return {};
  }

  bool HitTest(ViewNode&, Point position) const override {
    return presented_ && !area_.IsEmpty() && FitFrame(area_, presented_->info.viewport).Contains(position);
  }

  PointerResult OnPointer(ViewNode&, const PointerEvent& event) override {
    if (!presented_) return PointerResult::Ignored;
    auto mapped = event;
    const auto placement = FitFrame(area_, presented_->info.viewport);
    const auto contact = contacts_.find(event.pointer_id);
    if (contact == contacts_.end() && (!placement.Contains(event.position) || event.type != PointerEventType::Down)) {
      return PointerResult::Ignored;
    }
    if (placement.IsEmpty()) return PointerResult::Ignored;
    mapped.position = MapInput(event.position, placement);
    if (event.type == PointerEventType::Down) contacts_.insert(event.pointer_id);
    if (event.type == PointerEventType::Cancel ||
        (event.type == PointerEventType::Up && event.pressed_buttons == PointerButton::None)) {
      contacts_.erase(event.pointer_id);
    }
    if (!session_.SendPointerEvent(presented_->info.viewport_revision, mapped)) return PointerResult::Ignored;
    return PointerResult::Capture;
  }

  bool Scroll(ViewNode& node, const ScrollInputEvent& event) {
    if (!presented_) return false;
    const Point wheel{event.delta_x, event.delta_y};
    const auto local = node.WindowToLocal(event.position);
    const auto local_end = node.WindowToLocal(event.position + wheel);
    const auto local_vel = node.WindowToLocal(event.position + event.release_velocity);
    const auto placement = FitFrame(area_, presented_->info.viewport);
    if (!local || !local_end || !local_vel || placement.IsEmpty() || !placement.Contains(*local)) return false;
    const float scale = placement.width / presented_->info.viewport.width;
    const auto delta = (*local_end - *local) * (1.0F / scale);
    const auto velocity = (*local_vel - *local) * (1.0F / scale);
    auto mapped = event;
    mapped.position = MapInput(*local, placement);
    mapped.delta_x = delta.x;
    mapped.delta_y = delta.y;
    mapped.release_velocity = velocity;
    const auto sequence = session_.SendScrollEvent(presented_->info.viewport_revision, mapped);
    if (sequence && options_.remaining_scroll && scroll_.size() < 128) {
      const auto origin = node.LocalToWindow({});
      const auto x_axis = node.LocalToWindow({scale, 0}) - origin;
      const auto y_axis = node.LocalToWindow({0, scale}) - origin;
      scroll_.emplace(sequence, ScrollRequest{wheel, x_axis, y_axis});
    }
    return sequence != 0;
  }

private:
  struct Lifetime {
    RemoteViewExtension* owner = nullptr;
  };

  struct ScrollRequest {
    Point delta;
    Point x_axis;
    Point y_axis;
  };

  bool BindSession() {
    if (session_ == requested_session_) return false;
    RetireBinding();
    session_ = requested_session_;
    if (!session_.IsOpen()) return true;
    const auto weak = std::weak_ptr(lifetime_);
    editor_ = std::make_shared<detail::RemoteEditor>(session_);
    subscription_ = session_.Subscribe({
        .frame = [weak](auto frame) {
          if (auto state = weak.lock(); state && state->owner) state->owner->QueueFrame(std::move(frame));
        },
        .input_result = [weak](auto result) {
          if (auto state = weak.lock(); state && state->owner) state->owner->ScrollCompleted(result);
        },
        .text_input = [weak](auto snapshot) {
          if (auto state = weak.lock(); state && state->owner) state->owner->UpdateText(std::move(snapshot));
        },
        .text_result = [weak](auto result) {
          if (auto state = weak.lock(); state && state->owner) state->owner->editor_->Complete(result);
        },
        .closed = [weak] {
          if (auto state = weak.lock(); state && state->owner) state->owner->ClearFrame();
        },
    });
    if (auto frame = session_.LatestFrame()) QueueFrame(std::move(frame));
    session_.SetInputFocus(focused_);
    return true;
  }

  void UpdateText(std::optional<RemoteTextInput> snapshot) {
    const auto keyboard = snapshot ? snapshot->keyboard_visible : std::nullopt;
    if (editor_) editor_->Update(std::move(snapshot));
    if (keyboard) {
      if (*keyboard) ShowKeyboard();
      else HideKeyboard();
    }
    InvalidatePaint(PaintInvalidation::Content);
  }

  void RetireBinding() {
    subscription_.Reset();
    editor_.reset();
    decode_.Cancel();
    decoding_ = false;
    pending_.reset();
    presented_.reset();
    drawing_.reset();
    bitmap_ = {};
    contacts_.clear();
    scroll_.clear();
    last_size_.reset();
  }

  Point MapInput(Point position, Rect placement) const {
    const auto viewport = presented_->info.viewport;
    return {(position.x - placement.x) * viewport.width / placement.width,
            (position.y - placement.y) * viewport.height / placement.height};
  }

  void ScrollCompleted(InputResult result) {
    auto found = scroll_.find(result.sequence);
    if (found == scroll_.end()) return;
    const auto request = found->second;
    scroll_.erase(found);
    const auto consumed = request.x_axis * result.consumed_scroll.x + request.y_axis * result.consumed_scroll.y;
    if (options_.remaining_scroll) options_.remaining_scroll(request.delta - consumed);
  }

  void QueueFrame(std::shared_ptr<const RemoteFrame> frame) {
    pending_ = std::move(frame);
    if (!decoding_) {
      decoding_ = true;
      decode_ = tasks_.Launch(DecodeNext(lifetime_));
    }
  }

  static Task<void> DecodeNext(std::shared_ptr<Lifetime> state) {
    while (state->owner && state->owner->pending_) {
      auto frame = std::exchange(state->owner->pending_, {});
      try {
        if (frame->info.format == FrameFormat::DrawingCommands) {
          auto drawing = detail::DecodeDrawingCommands(frame->Data());
          state->owner->Present(std::move(frame), {}, std::move(drawing));
        } else {
          auto bitmap = co_await frame->ToBitmapAsync();
          if (state->owner) state->owner->Present(std::move(frame), std::move(bitmap), std::nullopt);
        }
      } catch (const std::exception&) {
      }
    }
    if (state->owner) state->owner->decoding_ = false;
  }

  void Present(std::shared_ptr<const RemoteFrame> frame, Bitmap bitmap,
               std::optional<detail::DrawingProgram> drawing) {
    if (presented_ && presented_->info.viewport_revision != frame->info.viewport_revision) contacts_.clear();
    presented_ = std::move(frame);
    bitmap_ = std::move(bitmap);
    drawing_ = std::move(drawing);
    InvalidatePaint(PaintInvalidation::Content);
  }

  void ClearFrame() {
    pending_.reset();
    decode_.Cancel();
    decoding_ = false;
    presented_.reset();
    drawing_.reset();
    bitmap_ = {};
    if (editor_) editor_->Update(std::nullopt);
    contacts_.clear();
    scroll_.clear();
    InvalidatePaint(PaintInvalidation::Content);
  }

  TaskScope tasks_;
  std::shared_ptr<Lifetime> lifetime_;
  RenderSession requested_session_;
  RenderSession session_;
  RenderSubscription subscription_;
  std::shared_ptr<detail::RemoteEditor> editor_;
  RemoteViewOptions options_;
  TaskHandle decode_;
  std::shared_ptr<const RemoteFrame> pending_;
  std::shared_ptr<const RemoteFrame> presented_;
  Bitmap bitmap_;
  std::optional<detail::DrawingProgram> drawing_;
  Rect area_{};
  std::optional<Size> last_size_;
  std::unordered_set<std::int64_t> contacts_;
  std::map<std::uint64_t, ScrollRequest> scroll_;
  bool decoding_ = false;
  bool focused_ = false;
};

} // namespace

View RemoteView(RenderSession session, RemoteViewOptions options) {
  return Scope([session = std::move(session), options = std::move(options)] {
    Lifecycle([session] {
      session.SetVisible(true);
      return [session] { session.SetVisible(false); };
    }, session);

    auto binding = std::make_shared<ViewBinding>();
    return Canvas([binding](PaintContext& paint, Size size) {
        if (binding->paint) binding->paint(paint, size);
      })
        .With(Focusable{}, RemoteViewModifier{session, options, binding})
        .On<ViewEvents::ScrollInput>([binding](const ScrollInputEvent& event) {
          return binding->forward && binding->forward(event);
        });
  });
}

} // namespace huxerui::remote_render
