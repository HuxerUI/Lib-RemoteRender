#include "remote_editor.h"

namespace huxerui::remote_render::detail {

RemoteEditor::RemoteEditor(RenderSession session) : session_(std::move(session)) {}

void RemoteEditor::Update(std::optional<RemoteTextInput> snapshot) {
  const auto previous = snapshot_ ? snapshot_->state : TextInputState{};
  snapshot_ = std::move(snapshot);
  if (!snapshot_ || snapshot_->state.session_id != previous.session_id) {
    pending_.clear();
    ready_ = false;
  }
  if (!snapshot_ || !pending_.empty()) return;

  const auto& context = snapshot_->context;
  const bool secure = snapshot_->configuration.secure;
  std::optional<TextEditingValue> value;
  if (context.result_code == TextInputResultCode::Ok && context.slice_start == 0 &&
      context.total_length >= 0 && context.total_length <= 4096) {
    auto text = secure ? std::string(static_cast<std::size_t>(context.total_length), ' ') : context.text;
    auto editing = TextEditingValue::FromText(std::move(text));
    if (editing.selection.active == context.total_length) {
      editing.selection = snapshot_->state.selection;
      editing.composition = snapshot_->state.composition;
      value = std::move(editing);
    }
  }

  if (value && secure && ready_ && snapshot_->state.composition &&
      snapshot_->state.composition == buffer_.Value().composition &&
      snapshot_->state.selection == buffer_.Value().selection &&
      context.total_length == buffer_.Context(0, 0, 0).total_length) {
    return;
  }
  if (value && ready_ && *value == buffer_.Value()) return;
  ready_ = value && !value->composition && buffer_.Reset(std::move(*value));
  state_.selection = snapshot_->state.selection;
  state_.composition = snapshot_->state.composition;
  ++state_.revision;
  if (snapshot_->state.session_id != previous.session_id ||
      snapshot_->state.content_revision != previous.content_revision) {
    ++state_.content_revision;
  }
}

void RemoteEditor::Complete(const RemoteTextResult& result) {
  if (!snapshot_ || result.session_id != snapshot_->state.session_id || pending_.erase(result.sequence) == 0) return;
  if (result.result.result_code != TextInputResultCode::Ok) {
    ready_ = false;
  }
}

void RemoteEditor::SetPlacement(Rect placement, Size viewport, std::uint64_t viewport_revision) {
  if (placement_ != placement || viewport_ != viewport) ++state_.revision;
  placement_ = placement;
  viewport_ = viewport;
  viewport_revision_ = viewport_revision;
}

bool RemoteEditor::IsActive() const noexcept {
  return snapshot_.has_value();
}

TextInputConfiguration RemoteEditor::Configuration() const {
  return snapshot_ ? snapshot_->configuration : TextInputConfiguration{};
}

TextInputState RemoteEditor::State() const {
  return state_;
}

TextInputState RemoteEditor::BeginTextInput(TextInputSessionId session_id) {
  state_.session_id = session_id;
  return state_;
}

TextInputApplyResult RemoteEditor::ApplyTextInput(const TextInputCommandBatch& batch) {
  if (batch.session_id == 0 || batch.session_id != state_.session_id || !snapshot_ || !session_.IsOpen()) {
    return {TextInputResultCode::SessionMismatch};
  }
  if (snapshot_->configuration.read_only) return {TextInputResultCode::ReadOnly};
  if (!ready_) return {TextInputResultCode::Rejected};
  const auto previous_text = buffer_.Value().text;
  if (!buffer_.Apply(batch.commands)) return {TextInputResultCode::Rejected};

  auto remote = batch;
  remote.session_id = snapshot_->state.session_id;
  const auto sequence = session_.SendTextInputCommands(std::move(remote));
  if (!sequence) return {TextInputResultCode::SessionMismatch};
  pending_.insert(sequence);
  SetSelection(buffer_.Value(), buffer_.Value().text != previous_text);
  return {TextInputResultCode::Ok};
}

TextInputContext RemoteEditor::QueryTextInputContext(TextInputSessionId session_id, TextOffset start,
                                                     TextOffset length) const {
  if (!snapshot_ || session_id != state_.session_id || session_id == 0) {
    return {.result_code = TextInputResultCode::SessionMismatch, .session_id = session_id};
  }
  if (ready_ && !snapshot_->configuration.secure) return buffer_.Context(session_id, start, length);
  if (snapshot_->configuration.secure) {
    const auto total = ready_ ? buffer_.Context(session_id, 0, 0).total_length : snapshot_->context.total_length;
    return {.result_code = TextInputResultCode::Ok, .session_id = session_id, .total_length = total,
            .selection = state_.selection, .composition = state_.composition};
  }
  return {.result_code = TextInputResultCode::Rejected, .session_id = session_id};
}

TextInputGeometry RemoteEditor::QueryTextInputGeometry(TextInputSessionId session_id, TextRange range) const {
  if (!snapshot_ || session_id == 0 || session_id != state_.session_id) {
    return {.result_code = TextInputResultCode::SessionMismatch, .session_id = session_id};
  }
  if (viewport_.width <= 0 || viewport_.height <= 0 || snapshot_->viewport_revision != viewport_revision_ ||
      (range != state_.selection.Range() && range != TextRange{state_.selection.active, state_.selection.active})) {
    return {.result_code = TextInputResultCode::Rejected, .session_id = session_id};
  }
  auto geometry = snapshot_->geometry;
  geometry.session_id = session_id;
  geometry.caret = MapGeometry(geometry.caret);
  for (auto& rect : geometry.range_rects) rect = MapGeometry(rect);
  return geometry;
}

TextInputPositionResult RemoteEditor::QueryTextInputPosition(TextInputSessionId session_id, Point) const {
  return {.result_code = state_.session_id == session_id ? TextInputResultCode::Rejected
                                                       : TextInputResultCode::SessionMismatch,
          .session_id = session_id};
}

TextInputKeyResult RemoteEditor::HandleTextKey(const KeyEvent& event) {
  if (state_.session_id != 0 && viewport_revision_ != 0 && (event.key == Key::Enter || event.key == Key::NumpadEnter) &&
      session_.SendKeyEvent(viewport_revision_, event)) {
    return TextInputKeyResult::Handled;
  }
  return TextInputKeyResult::Unhandled;
}

void RemoteEditor::EndTextInput(TextInputSessionId session_id, TextInputEndReason) {
  if (state_.session_id == session_id) state_.session_id = 0;
}

void RemoteEditor::SetSelection(const TextEditingValue& value, bool contents_changed) {
  if (contents_changed || value.selection != state_.selection || value.composition != state_.composition) {
    state_.selection = value.selection;
    state_.composition = value.composition;
    ++state_.revision;
  }
  if (contents_changed) ++state_.content_revision;
}

Rect RemoteEditor::MapGeometry(Rect geometry) const {
  const float scale = placement_.width / viewport_.width;
  return {placement_.x + geometry.x * scale, placement_.y + geometry.y * scale,
          geometry.width * scale, geometry.height * scale};
}

} // namespace huxerui::remote_render::detail
