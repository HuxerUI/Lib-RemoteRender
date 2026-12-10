#pragma once

#include <huxerui/remote_render.h>
#include "text_mirror.h"


#include <set>

namespace huxerui::remote_render::detail {

/// Maintains the receiver's synchronous text-input context while ordered edits travel to the source.
class RemoteEditor final : public TextInputClient {
public:
  explicit RemoteEditor(RenderSession session);

  void Update(std::optional<RemoteTextInput> snapshot);

  void Complete(const RemoteTextResult& result);

  void SetPlacement(Rect placement, Size viewport, std::uint64_t viewport_revision);

  bool IsActive() const noexcept;

  TextInputConfiguration Configuration() const override;

  TextInputState State() const override;

  TextInputState BeginTextInput(TextInputSessionId session_id) override;

  TextInputApplyResult ApplyTextInput(const TextInputCommandBatch& batch) override;

  TextInputContext QueryTextInputContext(TextInputSessionId session_id, TextOffset start,
                                        TextOffset length) const override;

  TextInputGeometry QueryTextInputGeometry(TextInputSessionId session_id, TextRange range) const override;

  TextInputPositionResult QueryTextInputPosition(TextInputSessionId session_id, Point point) const override;

  TextInputKeyResult HandleTextKey(const KeyEvent&) override;

  void EndTextInput(TextInputSessionId session_id, TextInputEndReason reason) override;

private:
  void SetSelection(const TextEditingValue& value, bool contents_changed);

  Rect MapGeometry(Rect geometry) const;

  RenderSession session_;
  std::optional<RemoteTextInput> snapshot_;
  TextMirror buffer_;
  TextInputState state_;
  std::set<std::uint64_t> pending_;
  Rect placement_{};
  Size viewport_{};
  std::uint64_t viewport_revision_ = 0;
  bool ready_ = false;
};

} // namespace huxerui::remote_render::detail
