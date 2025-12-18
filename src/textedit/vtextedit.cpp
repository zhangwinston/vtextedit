#include <vtextedit/vtextedit.h>

#include <QAbstractTextDocumentLayout>
#include <QApplication>
#include <QDebug>
#include <QGuiApplication>
#include <QInputMethod>
#include <QKeyEvent>
#include <QMenu>
#include <QMimeData>
#include <QPaintEvent>
#include <QPainter>
#include <QRegularExpression>
#include <QResizeEvent>
#include <QScopedValueRollback>
#include <QScrollBar>
#include <QTextBlock>
#include <QTextDocumentFragment>
#include <QTextLayout>
#include <QTimer>
#include <QWheelEvent>

#include <inputmode/abstractinputmode.h>
#include <vtextedit/texteditutils.h>
#include <vtextedit/textutils.h>

#include "autoindenthelper.h"
#include "scrollbar.h"

using namespace vte;

int VTextEdit::Key::GetKeyReleaseCount() const {
  int cnt = 0;
  if (m_key > 0) {
    ++cnt;
  }
  if (m_modifiers & Qt::ControlModifier) {
    ++cnt;
  }
  if (m_modifiers & Qt::ShiftModifier) {
    ++cnt;
  }
  if (m_modifiers & Qt::MetaModifier) {
    ++cnt;
  }
  return cnt;
}

bool VTextEdit::s_forceInputMethodDisabled = false;

VTextEdit::VTextEdit(QWidget *p_parent) : QTextEdit(p_parent) {
  // Use custom vertical scrollbar.
  setVerticalScrollBar(new ScrollBar(this));

  installEventFilter(this);

  m_cursorPositionChangeTime.start();
  connect(this, &QTextEdit::cursorPositionChanged, this, &VTextEdit::handleCursorPositionChange);

  connect(this->document(), &QTextDocument::contentsChanged, this, [this]() {
    // Only emit the contensChanged signal when there is modification to the
    // contents. Begin and end an edit block without other operation will result
    // in a fake contentsChanged. Rehighlighting a block will also result in a
    // fake contentsChanged.
    if (document()->revision() == m_lastDocumentRevisionWithChanges) {
      emit contentsChanged();
    }
  });

  connect(this->document(), &QTextDocument::contentsChange, this,
          [this](int p_position, int p_charsRemoved, int p_charsAdded) {
            Q_UNUSED(p_position);
            if (p_charsRemoved != 0 || p_charsAdded != 0) {
              m_lastDocumentRevisionWithChanges = document()->revision();
            }
          });

  // ATTENTION: we rely on the Qt fact that this slot will be called before
  // all other slots connected to selectionChanged.
  connect(this, &QTextEdit::selectionChanged, this, [this]() {
    if (m_selectionChangedByOverride) {
      m_selectionChangedByOverride = false;
      return;
    }

    auto cursor = textCursor();
    if (cursor.hasSelection()) {
      m_selections.m_selection = Selection(cursor.position(), cursor.anchor());
    } else {
      m_selections.m_selection.clear();
    }
    m_selections.m_overriddenSelection.clear();
  });

  m_updateCursorWidthTimer = new QTimer(this);
  m_updateCursorWidthTimer->setSingleShot(true);
  m_updateCursorWidthTimer->setInterval(c_updateCursorWidthTimerInterval);
  connect(m_updateCursorWidthTimer, &QTimer::timeout, this,
          &VTextEdit::updateCursorWidthToNextChar);
}

void VTextEdit::handleCursorPositionChange() {
  bool prepared = false;
  if (m_cursorNavigationState && m_cursorNavigationState->m_installPending) {
    auto &navigation = *m_cursorNavigationState;
    // Consume before any receiver can reenter: only this exact installation is prepared.
    navigation.m_installPending = false;
    if (m_cursorProjectionEnabled) {
      const auto current = cursorNavigationState();
      prepared = current.m_sourceRevision == navigation.m_sourceRevision &&
                 current.m_position == navigation.m_preparedPosition &&
                 current.m_anchor == navigation.m_preparedAnchor &&
                 current.m_mode == navigation.m_preparedMode;
    }
  }
  if (m_cursorProjectionEnabled && !prepared) {
    normalizeCursorInProjection();
  }

  const int intervalThreshold = 50;
  const int interval = m_cursorPositionChangeTime.restart();

  auto cursor = textCursor();
  auto tb = cursor.block();
  if (!tb.isVisible()) {
    // Qt can leave the cursor in hidden source when crossing a fold or clicking
    // below a folded document tail. Follow the movement, then try the other side.
    const auto visibleBlock = [](QTextBlock p_block, bool p_forward) {
      while (p_block.isValid() && !p_block.isVisible()) {
        p_block = p_forward ? p_block.next() : p_block.previous();
      }
      return p_block;
    };
    bool forward = tb.blockNumber() > m_cursorLine;
    tb = visibleBlock(tb, forward);
    if (!tb.isValid()) {
      forward = !forward;
      tb = visibleBlock(cursor.block(), forward);
    }
    if (!tb.isValid()) {
      return;
    }
    // A folded tail has no following block: stay at its visible header's end.
    const int position = tb.position() + (forward ? 0 : tb.length() - 1);
    cursor.setPosition(position,
                       cursor.hasSelection() ? QTextCursor::KeepAnchor : QTextCursor::MoveAnchor);
    setTextCursor(cursor);
    return;
  }

  // Update the cursor width if we draw cursor as block.
  if (m_drawCursorAsBlock != DrawCursorAsBlock::None) {
    // Avoid flicker in user interaction.
    if (interval >= intervalThreshold) {
      m_updateCursorWidthTimer->start(0);
    } else {
      m_updateCursorWidthTimer->start(c_updateCursorWidthTimerInterval);
    }
  }

  const int previousLine = m_cursorLine;
  int line = tb.blockNumber();
  if (line != m_cursorLine) {
    m_cursorLine = line;
    emit cursorLineChanged();
  }

  checkCenterCursor();
  if (line > previousLine) {
    ensureBottomCursorMargin(c_bottomCursorMarginLines);
  }
}

void VTextEdit::resizeEvent(QResizeEvent *p_event) {
  // Apply readable-width margins BEFORE QTextEdit lays out the document, so
  // relayoutDocument() sees the post-margin viewport width. QAbstractScrollArea
  // has already run layoutChildren() for the new widget size (old margins).
  updateContentWidthMargins();
  QTextEdit::resizeEvent(p_event);
  emit resized();
}

void VTextEdit::paintEvent(QPaintEvent *p_event) {
  QTextEdit::paintEvent(p_event);

  if (m_placeholderText.isEmpty()) {
    return;
  }
  auto *doc = document();
  if (!doc || !doc->isEmpty()) {
    return;
  }
  const auto firstBlock = doc->firstBlock();
  if (firstBlock.isValid() && firstBlock.layout() &&
      !firstBlock.layout()->preeditAreaText().isEmpty()) {
    return;
  }

  const qreal margin = doc->documentMargin();
  qreal top = margin;
  if (firstBlock.isValid() && doc->documentLayout()) {
    top = doc->documentLayout()->blockBoundingRect(firstBlock).top();
  }
  const int xOffset = horizontalScrollBar() ? horizontalScrollBar()->value() : 0;
  const int yOffset = verticalScrollBar() ? verticalScrollBar()->value() : 0;
  QRectF rect = viewport()->rect();
  rect.adjust(margin - xOffset, top - yOffset, -margin - xOffset, -margin - yOffset);

  QPainter painter(viewport());
  painter.setClipRect(p_event->rect());
  painter.setPen(viewport()->palette().placeholderText().color());
  painter.drawText(rect, Qt::AlignTop | Qt::TextWordWrap, m_placeholderText);
}

void VTextEdit::wheelEvent(QWheelEvent *p_event) {
  if (p_event->modifiers() & Qt::ControlModifier) {
    // Let editor to zoom. Explicitly ignore it.
    p_event->ignore();
    return;
  }
  if (p_event->modifiers() & Qt::ShiftModifier) {
    const auto horizontalDelta = [](const QPoint &p_delta) {
      return qAbs(p_delta.x()) > qAbs(p_delta.y()) ? p_delta.x() : p_delta.y();
    };
    if (!p_event->pixelDelta().isNull()) {
      // Pixel deltas already include the system's natural scrolling direction.
      auto bar = horizontalScrollBar();
      bar->setValue(bar->value() - horizontalDelta(p_event->pixelDelta()));
    } else {
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
      const auto pos = p_event->position();
      const auto globalPos = p_event->globalPosition();
#else
      const auto pos = QPointF(p_event->pos());
      const auto globalPos = p_event->globalPosF();
#endif
      // Retain Qt's wheel steps and fractional deltas, without Shift's page step.
      QWheelEvent horizontalEvent(pos, globalPos, QPoint(),
                                  QPoint(horizontalDelta(p_event->angleDelta()), 0),
                                  p_event->buttons(), p_event->modifiers() & ~Qt::ShiftModifier,
                                  p_event->phase(), p_event->inverted(), p_event->source());
      QTextEdit::wheelEvent(&horizontalEvent);
    }
    // Do not fall back to vertical scrolling at a horizontal boundary.
    p_event->accept();
    return;
  }
  QTextEdit::wheelEvent(p_event);
}

void VTextEdit::mousePressEvent(QMouseEvent *p_event) { QTextEdit::mousePressEvent(p_event); }

void VTextEdit::mouseReleaseEvent(QMouseEvent *p_event) {
  QTextEdit::mouseReleaseEvent(p_event);
  emit mouseReleased(p_event);
}

QList<QTextCursor> VTextEdit::findAllText(const QString &p_text, FindFlags p_flags, int p_start,
                                          int p_end,
                                          QList<QRegularExpressionMatch> *p_regExpMatches) {
  QList<QTextCursor> results;
  if (p_regExpMatches) {
    p_regExpMatches->clear();
  }
  auto doc = document();
  TextUtils::forEachSearchMatch(doc->toRawText(), p_text, p_flags, p_start, p_end,
                                [&](const QRegularExpressionMatch &p_match) {
                                  QTextCursor cursor(doc);
                                  cursor.setPosition(p_match.capturedStart());
                                  cursor.setPosition(p_match.capturedEnd(),
                                                     QTextCursor::KeepAnchor);
                                  results.append(cursor);
                                  if (p_regExpMatches && (p_flags & FindFlag::RegularExpression)) {
                                    p_regExpMatches->append(p_match);
                                  }
                                  return true;
                                });
  if (p_text.isEmpty() || (p_start >= p_end && p_end >= 0)) {
    return QList<QTextCursor>();
  }

  int end = p_end == -1 ? document()->characterCount() + 1 : p_end;
  int start = p_start;
  int matched_start = -1;
  int matched_end = -1;

  if (p_flags & FindFlag::RegularExpression) {
    QStringList testList = TextUtils::listWithNewline(p_text);
    if (!testList.isEmpty()) {
      int start_first = p_start;
      int matched_list_start = -1;
      int matched_list_end = -1;
      while (start < end) {
        for (int i = 0; i < testList.count(); ++i) {
          QTextCursor cursor = matchText(testList.at(i), p_flags, start, end);
          if (cursor.isNull() == false) {
            start = cursor.selectionEnd(); // Æ¥Åä³É¹¦µÄËÑË÷Î²²¿£¬++iÑ­»·µÄÆðÊ¼µØÖ·
            matched_start = cursor.selectionStart();
            matched_end = cursor.selectionEnd();
            if (i == 0) { // Æ¥ÅäÆðÊ¼Î»ÖÃ
              matched_list_start = matched_start;
              matched_list_end = matched_start;

              start_first =
                  start; // µÚ1ÏîÆ¥Åä³É¹¦µÄËÑË÷Î²²¿£¬ÁÙÊ±±£´æ£¬ºóÃæ¿ÉÄÜÒªÖØÐÂ½øÈëforÑ­»·ÆðÊ¼µØÖ·
              if (matched_start == matched_end) // ³¤¶ÈÎª0µ÷ÕûËÑË÷Î»ÖÃ±ÜÃâ½øÈëwhileËÀÑ­»·
                ++start_first;
            }
            if (matched_list_end == matched_start) {
              // µ±Ç°Ïî¸úÇ°ÃæµÄÆ¥ÅäÊÇ³É¹¦µÄ²¢ÇÒÊÇÏàÁ¬µÄ£¬¼ÌÐøforÑ­»·£¬Æ¥ÅäÏÂÒ»Ïî
              matched_list_end = matched_end;
              continue;
            }
          }

          // µÚÒ»ÏîÒÑ¾­Æ¥Åä³É¹¦£¬µ«ºóÃæÄ³ÏîÆ¥ÅäÊ§°Ü£¬Ìø³öfor£¬ÖØÐÂ½øÈëwhileÑ­»·
          matched_list_start = -1;
          matched_list_end = -1;
          start = start_first;

          // µÚÒ»ÏîÆ¥ÅäÊ§°Ü£¬ÔòÌø³öfor£¬ Í¬Ê±ÉèÖÃstartµ½Ä©Î²£¬ÒÔÖÕÖ¹while
          if (i == 0) {
            start = end;
          }
          break;
        }

        if (matched_list_start != -1 && matched_list_end != -1) {
          // listÖÐËùÓÐÏî¶¼Æ¥Åä³É¹¦£¬±£´æµ½½á¹ûÁÐ±í£¬startÎ»ÖÃ´ÓÕâ´ÎÆ¥Åä³É¹¦µÄÎ²²¿ÖØÐÂ¿ªÊ¼
          QTextCursor cursor = textCursor();
          cursor.setPosition(matched_list_start);
          cursor.setPosition(matched_list_end, QTextCursor::KeepAnchor);
          results.append(cursor);
          start = matched_list_end;
          continue;
        }
      }
      return results;
    }
  }
  // no newline search here
  while (start < end) {
    QTextCursor cursor = matchText(p_text, p_flags, start, end);
    if (!cursor.isNull()) {
      start = cursor.selectionEnd(); // Æ¥Åä³É¹¦µÄËÑË÷Î²²¿£¬++iÑ­»·µÄÆðÊ¼µØÖ·
      results.append(cursor);
      if (start == cursor.selectionStart()) // ³¤¶ÈÎª0µ÷ÕûËÑË÷Î»ÖÃ±ÜÃâËÀÑ­»·
        ++start;
      continue;
    }
    break; // ËÑË÷²»³É¹¦ÖÕÖ¹while
  }
  return results;
}
// modify by zhangyw for find newline

QTextCursor VTextEdit::findText(const QString &p_text, FindFlags p_flags, int p_start) {
  auto doc = document();
  if (p_start < 0 || p_start >= doc->characterCount()) {
    return QTextCursor();
  }
  const bool backward = p_flags & FindFlag::FindBackward;
  QTextCursor candidate;
  bool beforeStart = false;
  TextUtils::forEachSearchMatch(
      doc->toRawText(), p_text, p_flags, 0, -1, [&](const QRegularExpressionMatch &p_match) {
        const int start = p_match.capturedStart();
        if (backward && start >= p_start && beforeStart) {
          return false;

  auto flags = findFlagsToDocumentFindFlags(p_flags);
  if (p_flags & FindFlag::RegularExpression) {
    // add by zhangyw for find newline
    if (p_text.compare("\\n", Qt::CaseInsensitive) == 0) {
      QTextCursor cursor = textCursor();
      cursor.setPosition(p_start);
      cursor.movePosition(QTextCursor::EndOfBlock);
      if (cursor.movePosition(QTextCursor::NextCharacter, QTextCursor::KeepAnchor))
        return cursor;
    }
    // add by zhangyw for find newline

    QRegularExpression regex(p_text);
    if (!regex.isValid()) {
      return QTextCursor();
    }
        if (backward || candidate.isNull() || start >= p_start) {
          candidate = QTextCursor(doc);
          candidate.setPosition(start);
          candidate.setPosition(p_match.capturedEnd(), QTextCursor::KeepAnchor);
        }
        beforeStart = start < p_start;
        return backward || start < p_start;
      }
  return candidate;
}

// add by zhangyw for find newline
QTextCursor VTextEdit::matchText(const QString &p_text, FindFlags p_flags, int p_start, int p_end) {
  if (p_text.isEmpty()) {
    return QTextCursor();
  }

  auto flags = findFlagsToDocumentFindFlags(p_flags);
  if (p_flags & FindFlag::RegularExpression) {

    if (p_text.compare("\\n", Qt::CaseInsensitive) == 0) {
      QTextCursor cursor = textCursor();
      cursor.setPosition(p_start);
      cursor.movePosition(QTextCursor::EndOfBlock);
      if (cursor.movePosition(QTextCursor::NextCharacter, QTextCursor::KeepAnchor))
        return cursor;
    }

    QRegularExpression regex(p_text);
    if (!regex.isValid()) {
      return QTextCursor();
    }
    return matchTextInDocument(regex, flags, p_start, p_end);
  } else {
    return matchTextInDocument(p_text, flags, p_start, p_end);
  }
}
// add by zhangyw for find newline

void VTextEdit::setInputMode(const QSharedPointer<AbstractInputMode> &p_mode) {
  Q_ASSERT(p_mode != m_inputMode);
  if (m_inputMode) {
    m_inputMode->deactivate();
  }

  m_inputMode = p_mode;
  if (m_inputMode) {
    m_inputMode->activate();
  }
}

QSharedPointer<AbstractInputMode> VTextEdit::getInputMode() const { return m_inputMode; }

void VTextEdit::keyPressEvent(QKeyEvent *p_event) {
  auto before = m_cursorProjectionEnabled ? cursorNavigationState() : CursorNavigationState{};
  QScopedValueRollback<CursorNavigationState *> navigationGuard(
      m_cursorNavigationState, m_cursorProjectionEnabled ? &before : nullptr);
  if (!m_inputMode || !m_inputMode->handleKeyPress(p_event)) {
    if (m_inputMode) {
      m_inputMode->preKeyPressDefaultHandle(p_event);
    }

    handleDefaultKeyPress(p_event);

    if (m_inputMode) {
      m_inputMode->postKeyPressDefaultHandle(p_event);
    }
  }
  if (m_cursorNavigationState) {
    finishCursorNavigation(before);
  }
}

// add by zhangyw count is zero, change disable mode to enable
void VTextEdit::recoverInputMethodEnabled() {
  if (m_leaderKeyReleaseCount <= 0 && m_navigationKeyCount <= 0) {
    if (m_inputMethodDisabledAfterLeaderKey || m_navigationMode) {
      m_inputMethodDisabledAfterLeaderKey = false;
      m_navigationMode = false;
      setInputMethodEnabled(true);
    }
  }
}
// add by zhangyw count is zero, change disable mode to enable

void VTextEdit::keyReleaseEvent(QKeyEvent *p_event) {
  if (m_leaderKeyReleaseCount > 0) {
    m_leaderKeyReleaseCount--;
  }
  if (m_leaderKeyReleaseCount <= 0) {
    if (m_navigationMode == false && m_navigationModeWithLeaderKey &&
        m_navigationModeKeysToSkip.m_key == p_event->key() &&
        m_navigationModeKeysToSkip.m_modifiers == p_event->modifiers()) {
      m_navigationKeyCount = 2;
      m_navigationMode = true;
    }
  }
  recoverInputMethodEnabled();

  QTextEdit::keyReleaseEvent(p_event);
}

void VTextEdit::handleDefaultKeyPress(QKeyEvent *p_event) {
  const int key = p_event->key();
  const int modifiers = p_event->modifiers();

  bool isHandled = false;
  switch (key) {
  case Qt::Key_Tab:
    isHandled = handleKeyTab(p_event);
    break;

  case Qt::Key_Backtab:
    isHandled = handleKeyBacktab(p_event);
    break;

  case Qt::Key_Return:
    Q_FALLTHROUGH();
  case Qt::Key_Enter:
    isHandled = handleKeyReturn(p_event);
    break;

  case Qt::Key_ParenLeft:
    isHandled = handleOpeningBracket(QLatin1Char('('), QLatin1Char(')'));
    break;

  case Qt::Key_ParenRight:
    isHandled = handleClosingBracket(QLatin1Char('('), QLatin1Char(')'));
    break;

  case Qt::Key_BracketLeft:
    isHandled = handleOpeningBracket(QLatin1Char('['), QLatin1Char(']'));
    break;

  case Qt::Key_BracketRight:
    isHandled = handleClosingBracket(QLatin1Char('['), QLatin1Char(']'));
    break;

  case Qt::Key_BraceLeft:
    isHandled = handleOpeningBracket(QLatin1Char('{'), QLatin1Char('}'));
    break;

  case Qt::Key_BraceRight:
    isHandled = handleClosingBracket(QLatin1Char('{'), QLatin1Char('}'));
    break;

  case Qt::Key_Apostrophe:
    isHandled = handleOpeningBracket(QLatin1Char('\''), QLatin1Char('\''));
    break;

  case Qt::Key_QuoteDbl:
    isHandled = handleOpeningBracket(QLatin1Char('"'), QLatin1Char('"'));
    break;

  case Qt::Key_Backspace:
    isHandled = handleBracketRemoval() || handleKeyInProjection(p_event);
    break;

  case Qt::Key_Delete:
  case Qt::Key_Left:
  case Qt::Key_Right:
    isHandled = handleKeyInProjection(p_event);
    break;

  case Qt::Key_Down:
    // Start scrolling before the caret reaches the viewport bottom, and always
    // try to fully reveal content under the current block (e.g. inplace image
    // preview on the last line) after the move.
    if (modifiers == Qt::NoModifier || modifiers == Qt::KeypadModifier) {
      QTextEdit::keyPressEvent(p_event);
      isHandled = true;

      ensureBottomCursorMargin(c_bottomCursorMarginLines);

      auto *vbar = verticalScrollBar();
      if (vbar && vbar->value() < vbar->maximum()) {
        if (auto *layout = document()->documentLayout()) {
          const QRectF blockRect = layout->blockBoundingRect(textCursor().block());
          const int top = TextEditUtils::contentOffsetAtTop(this);
          const int overflow = qRound(blockRect.bottom()) - top - viewport()->height();
          if (overflow > 0) {
            const int room = vbar->maximum() - vbar->value();
            const int delta =
                qMin(overflow, qMin(room, qMax(0, cursorRect().top())));
            if (delta > 0) {
              vbar->setValue(vbar->value() + delta);
            }
          }
        }
      }
    }
    break;

  default:
    break;
  }

  // Qt's bug: Ctrl+V won't call canInsertFromMimeData().
  // https://bugreports.qt.io/browse/QTBUG-89752
  // Solution is to call canPaste() before the default behavior.
#ifndef QT_NO_CLIPBOARD
  if (p_event == QKeySequence::Paste) {
    if (!canPaste()) {
      // No need to call the default behavior to paste contents.
      isHandled = true;
    }
  }
#endif

  if (m_cursorProjectionEnabled && !isHandled && !isReadOnly() && !p_event->text().isEmpty() &&
      p_event->text().at(0).isPrint() &&
      (!(modifiers & (Qt::ControlModifier | Qt::MetaModifier)) ||
       ((modifiers & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier)) ==
        (Qt::ControlModifier | Qt::AltModifier)))) {
    auto cursor = textCursor();
    if (cursor.hasSelection() && replaceTextInProjection(cursor, p_event->text())) {
      setTextCursor(cursor);
      isHandled = true;
    }
  }
  if (!isHandled) {
    QTextEdit::keyPressEvent(p_event);
  }
}

bool VTextEdit::eventFilter(QObject *p_obj, QEvent *p_event) {
  switch (p_event->type()) {

  // add by zhangyw leaderkey skip, navigationMode skip extra keys
  case QEvent::FocusIn: {
    if (m_leaderKeyReleaseCount > 0) {
      m_leaderKeyReleaseCount = 0;
    }
    if (m_navigationKeyCount > 0) {
      m_navigationKeyCount = 0;
    }
    recoverInputMethodEnabled();
    break;
  }
  case QEvent::ShortcutOverride: {
    // This event is sent when a shortcut is about to trigger.
    // If the override event is accepted, the event is delivered
    // as a normal key press to the focus widget.
    QKeyEvent *ke = static_cast<QKeyEvent *>(p_event);
    if (m_inputMethodEnabled && ke->key() == m_leaderKeyToSkip.m_key &&
        ke->modifiers() == m_leaderKeyToSkip.m_modifiers) {
      setInputMethodEnabled(false);
      m_inputMethodDisabledAfterLeaderKey = true;
      m_leaderKeyReleaseCount = m_leaderKeyToSkip.GetKeyReleaseCount() +
                                1; // release count with function key, extra 1 letter
      break;
    }

    // add by zhangyw navigationmode shortcut without leaderkey
    if (m_inputMethodEnabled && m_navigationModeWithLeaderKey == false &&
        ke->key() == m_navigationModeKeysToSkip.m_key &&
        ke->modifiers() == m_navigationModeKeysToSkip.m_modifiers) {
      setInputMethodEnabled(false);
      m_navigationMode = true;
      m_navigationKeyCount = 2; // key count without function key, extra 2 letters
      break;
    }

    // add by zhangyw navigationmode keys can't deal with keyrelease, change here
    if (ke->modifiers() == Qt::NoModifier && m_navigationKeyCount > 0) {
      m_navigationKeyCount--;
      break;
    }
    recoverInputMethodEnabled();
    // add by zhangyw navigationmode keys can't deal with keyrelease, change here

    if (m_inputMode) {
      auto before = m_cursorProjectionEnabled ? cursorNavigationState() : CursorNavigationState{};
      QScopedValueRollback<CursorNavigationState *> navigationGuard(
          m_cursorNavigationState, m_cursorProjectionEnabled ? &before : nullptr);
      if (m_inputMode->stealShortcut(ke)) {
        if (m_cursorNavigationState) {
          finishCursorNavigation(before);
        }
        ke->accept();
        return true;
      }
    }

    break;
  }

  default:
    break;
  }

  return QTextEdit::eventFilter(p_obj, p_event);
}

void VTextEdit::setDrawCursorAsBlock(bool p_enabled, bool p_half) {
  DrawCursorAsBlock newVal = DrawCursorAsBlock::None;
  if (p_enabled) {
    newVal = p_half ? DrawCursorAsBlock::Half : DrawCursorAsBlock::Full;
  }

  if (newVal == m_drawCursorAsBlock) {
    return;
  }

  m_updateCursorWidthTimer->stop();
  m_drawCursorAsBlock = newVal;
  if (m_drawCursorAsBlock != DrawCursorAsBlock::None) {
    updateCursorWidthToNextChar();
  } else {
    setCursorWidth(1);
    repaintBlock(textCursor().block());
  }
}

void VTextEdit::updateCursorWidthToNextChar() {
  if (m_drawCursorAsBlock == DrawCursorAsBlock::None) {
    return;
  }

  int wid = 4;
  auto cursor = textCursor();
  auto block = cursor.block();
  if (!cursor.atBlockEnd()) {
#if 0
        // Calculate the char width via QFontMetrics.
        cursor.clearSelection();
        auto block = cursor.block();
        const QChar ch = block.text().at(cursor.positionInBlock());

        // Move cursor one step since charFormat() returns
        // the format of the character immediately before the cursor position().
        bool ret = cursor.movePosition(QTextCursor::NextCharacter);
        Q_ASSERT(ret);
        auto fmt = cursor.charFormat();
        QFontMetrics fm(fmt.font());
        wid = fm.horizontalAdvance(ch);
#endif
    // Calculate the char width via QTextLayout.
    bool succeed = false;
    const auto layout = block.layout();
    if (layout) {
      const int pib = cursor.positionInBlock();
      auto line = layout->lineForTextPosition(pib);
      if (line.isValid()) {
        wid = qAbs(line.cursorToX(pib + 1) - line.cursorToX(pib));
        succeed = true;
      }
    }

    if (!succeed) {
      // May be this block is not layouted yet.
      m_updateCursorWidthTimer->start(c_updateCursorWidthTimerInterval);
      return;
    }
  }

  if (m_drawCursorAsBlock == DrawCursorAsBlock::Half) {
    wid = qMax(1, (int)(wid * 1.0 / 2));
  }

  const int currentWidth = cursorWidth();
  if (wid != currentWidth) {
    // We need to manually update the larger rect to clean up the shadow when
    // width becomes smaller.
    const bool forceUpdate = wid < currentWidth;

    setCursorWidth(wid);

    if (forceUpdate) {
      repaintBlock(block);
    }
  }
}

void VTextEdit::repaintBlock(const QTextBlock &p_block) {
  emit document() -> documentLayout()->updateBlock(p_block);
}

const VTextEdit::Selections &VTextEdit::getSelections() const { return m_selections; }

const VTextEdit::Selection &VTextEdit::getSelection() const { return m_selections.getSelection(); }

bool VTextEdit::hasSelection() const { return getSelection().isValid(); }

QString VTextEdit::selectedText() const {
  const auto &selection = m_selections.getSelection();
  return getSelectedText(selection);
}

void VTextEdit::setCursorProjectionEnabled(bool p_enabled) {
  m_cursorProjectionEnabled = p_enabled;
}

bool VTextEdit::isCursorProjectionEnabled() const { return m_cursorProjectionEnabled; }

bool VTextEdit::moveCursorInProjection(QTextCursor &p_cursor,
                                       QTextCursor::MoveOperation p_operation,
                                       QTextCursor::MoveMode p_mode, int p_count) {
  if (!m_cursorProjectionEnabled) {
    return false;
  }
  bool handled = false;
  emit cursorMoveRequested(&p_cursor, p_operation, p_mode, p_count, &handled);
  return handled;
}

bool VTextEdit::replaceTextInProjection(QTextCursor &p_cursor, const QString &p_text) {
  if (!m_cursorProjectionEnabled || isReadOnly()) {
    return false;
  }
  bool handled = false;
  emit textReplacementRequested(&p_cursor, p_text, &handled);
  return handled;
}

VTextEdit::CursorNavigationState VTextEdit::cursorNavigationState() const {
  const auto cursor = textCursor();
  return {m_lastDocumentRevisionWithChanges, cursor.position(), cursor.anchor(),
          m_inputMode ? m_inputMode->editorMode() : EditorMode::NormalModeInsert};
}

void VTextEdit::finishCursorNavigation(const CursorNavigationState &p_before) {
  if (!m_cursorProjectionEnabled) {
    return;
  }
  const auto after = cursorNavigationState();
  if (after.m_sourceRevision == p_before.m_sourceRevision &&
      after.m_position == p_before.m_preparedPosition &&
      after.m_anchor == p_before.m_preparedAnchor && after.m_mode == p_before.m_preparedMode) {
    return;
  }
  // Vi i enters Insert without moving. An ordinary Insert/Overwrite toggle
  // must instead preserve an explicit formatting exit.
  const bool enteredViInsert =
      after.m_mode == EditorMode::ViModeInsert && p_before.m_mode != EditorMode::ViModeInsert;
  if (after.m_sourceRevision == p_before.m_sourceRevision &&
      (after.m_position != p_before.m_position || enteredViInsert) &&
      (after.m_mode == EditorMode::NormalModeInsert ||
       after.m_mode == EditorMode::NormalModeOverwrite ||
       after.m_mode == EditorMode::ViModeInsert)) {
    normalizeCursorInProjection(true);
  }
}

void VTextEdit::normalizeCursorInProjection(bool p_preferInside) {
  if (!m_cursorProjectionEnabled || m_normalizingCursor) {
    return;
  }
  QScopedValueRollback<bool> guard(m_normalizingCursor, true);
  auto cursor = textCursor();
  const int position = cursor.position();
  const int anchor = cursor.anchor();
  normalizeTemporaryCursorInProjection(cursor, p_preferInside);
  if (cursor.position() != position || cursor.anchor() != anchor) {
    setTextCursor(cursor);
  }
}

void VTextEdit::normalizeTemporaryCursorInProjection(QTextCursor &p_cursor, bool p_preferInside) {
  const int position = p_cursor.position();
  const int anchor = p_cursor.anchor();
  bool onCharacter = false;
  if (m_inputMode) {
    switch (m_inputMode->editorMode()) {
    case EditorMode::ViModeNormal:
    case EditorMode::ViModeVisual:
    case EditorMode::ViModeVisualLine:
    case EditorMode::ViModeVisualBlock:
    case EditorMode::ViModeReplace:
      onCharacter = true;
      break;
    default:
      break;
    }
  }
  emit cursorNormalizationRequested(&p_cursor, onCharacter,
                                    p_preferInside && !onCharacter && position == anchor);
  if (position != anchor) {
    const int normalizedPosition = p_cursor.position();
    p_cursor.setPosition(anchor);
    p_cursor.setPosition(normalizedPosition, QTextCursor::KeepAnchor);
  }
}

bool VTextEdit::handleKeyInProjection(QKeyEvent *p_event) {
  if (!m_cursorProjectionEnabled) {
    return false;
  }
  auto cursor = textCursor();
  QTextCursor::MoveOperation operation = QTextCursor::NoMove;
  QTextCursor::MoveMode mode = QTextCursor::MoveAnchor;
  if (p_event == QKeySequence::MoveToPreviousChar || p_event == QKeySequence::SelectPreviousChar) {
    operation = QTextCursor::Left;
    if (p_event == QKeySequence::SelectPreviousChar) {
      mode = QTextCursor::KeepAnchor;
    }
  } else if (p_event == QKeySequence::MoveToNextChar || p_event == QKeySequence::SelectNextChar) {
    operation = QTextCursor::Right;
    if (p_event == QKeySequence::SelectNextChar) {
      mode = QTextCursor::KeepAnchor;
    }
  }
  if (operation != QTextCursor::NoMove) {
    int count = 1;
    if (mode == QTextCursor::MoveAnchor && cursor.hasSelection()) {
      cursor.setPosition(operation == QTextCursor::Left ? cursor.selectionStart()
                                                        : cursor.selectionEnd());
      count = 0;
    }
    if (!moveCursorInProjection(cursor, operation, mode, count)) {
      return false;
    }
    auto *navigation = m_cursorNavigationState;
    if (mode == QTextCursor::MoveAnchor && navigation && !m_normalizingCursor &&
        m_cursorProjectionEnabled &&
        m_lastDocumentRevisionWithChanges == navigation->m_sourceRevision) {
      const auto editorMode =
          m_inputMode ? m_inputMode->editorMode() : EditorMode::NormalModeInsert;
      if (editorMode == EditorMode::NormalModeInsert ||
          editorMode == EditorMode::NormalModeOverwrite || editorMode == EditorMode::ViModeInsert) {
        {
          QScopedValueRollback<bool> guard(m_normalizingCursor, true);
          normalizeTemporaryCursorInProjection(cursor, true);
        }
        if (m_cursorProjectionEnabled &&
            m_lastDocumentRevisionWithChanges == navigation->m_sourceRevision &&
            editorMode ==
                (m_inputMode ? m_inputMode->editorMode() : EditorMode::NormalModeInsert)) {
          navigation->m_preparedPosition = cursor.position();
          navigation->m_preparedAnchor = cursor.anchor();
          navigation->m_preparedMode = editorMode;
          navigation->m_installPending = true;
        }
      }
    }
    // Do not hold the normalizer guard across installation: nested changes need Preserve.
    setTextCursor(cursor);
    if (navigation) {
      // A no-op installation may not emit cursorPositionChanged.
      navigation->m_installPending = false;
    }
    return true;
  }

  if (isReadOnly()) {
    return false;
  }
  if (p_event == QKeySequence::DeleteStartOfWord) {
    operation = QTextCursor::PreviousWord;
  } else if (p_event == QKeySequence::DeleteEndOfWord) {
    operation = QTextCursor::NextWord;
  } else if (p_event == QKeySequence::DeleteEndOfLine) {
    operation = QTextCursor::EndOfBlock;
  } else if (p_event == QKeySequence::Delete) {
    operation = QTextCursor::NextCharacter;
  } else if (p_event->key() == Qt::Key_Backspace && !(p_event->modifiers() & ~Qt::ShiftModifier)) {
    operation = QTextCursor::PreviousCharacter;
  } else {
    return false;
  }
  if (!cursor.hasSelection()) {
    const bool character =
        operation == QTextCursor::NextCharacter || operation == QTextCursor::PreviousCharacter;
    if (!character || !moveCursorInProjection(cursor, operation, QTextCursor::KeepAnchor)) {
      cursor.movePosition(operation, QTextCursor::KeepAnchor);
    } else if (!cursor.hasSelection()) {
      // A projected boundary has no visible character to delete. Native fallback
      // would instead delete the hidden source immediately behind the caret.
      return true;
    }
  }
  if (!replaceTextInProjection(cursor, {})) {
    // The temporary selection was never installed; Qt still sees the original caret.
    return false;
  }
  setTextCursor(cursor);
  return true;
}

void VTextEdit::removeSelectedText() {
  const auto &selection = m_selections.getSelection();
  if (isReadOnly() || !selection.isValid()) {
    return;
  }

  auto cursor = textCursor();
  if (cursor.selectionStart() != selection.start() || cursor.selectionEnd() != selection.end()) {
    cursor.setPosition(selection.start());
    cursor.setPosition(selection.end(), QTextCursor::KeepAnchor);
  }
  if (!replaceTextInProjection(cursor, {})) {
    cursor.removeSelectedText();
  }
  setTextCursor(cursor);
}

QString VTextEdit::getSelectedText(const Selection &p_selection) const {
  if (!p_selection.isValid()) {
    return QString();
  }

  auto cursor = textCursor();
  cursor.setPosition(p_selection.start());
  cursor.setPosition(p_selection.end(), QTextCursor::KeepAnchor);
  return cursor.selectedText();
}

void VTextEdit::setOverriddenSelection(int p_start, int p_end) {
  Selection newSelection(p_start, p_end);
  if (newSelection == m_selections.m_overriddenSelection) {
    return;
  }

  m_selections.m_overriddenSelection = newSelection;
  m_selectionChangedByOverride = true;
  emit selectionChanged();
}

void VTextEdit::clearOverriddenSelection() {
  if (m_selections.m_overriddenSelection.isValid()) {
    m_selections.m_overriddenSelection.clear();
    emit selectionChanged();
  }
}

QString VTextEdit::getTextByRange(int p_start, int p_end) const {
  auto doc = document();

  p_start = qMax(0, p_start);
  p_end = qMin(p_end, doc->characterCount());

  QString res;
  while (p_start < p_end) {
    res += doc->characterAt(p_start);
    ++p_start;
  }

  return res;
}

void VTextEdit::updateCursorWidth() {
  m_updateCursorWidthTimer->start(c_updateCursorWidthTimerInterval);
}

void VTextEdit::setCursorWidth(int p_width) {
  QTextEdit::setCursorWidth(p_width);
  emit cursorWidthChanged();
}

void VTextEdit::setPlaceholderText(const QString &p_text) {
  if (m_placeholderText == p_text) {
    return;
  }
  m_placeholderText = p_text;
  if (!QTextEdit::placeholderText().isEmpty()) {
    QTextEdit::setPlaceholderText(QString());
  }
  if (document() && document()->isEmpty()) {
    viewport()->update();
  }
}

QString VTextEdit::placeholderText() const { return m_placeholderText; }

void VTextEdit::checkCenterCursor() {
  const bool mouseButtonDown = QGuiApplication::mouseButtons() != Qt::NoButton;
  if (mouseButtonDown || m_centerCursor == CenterCursor::NeverCenter || isViewportWidgetFocused()) {
    return;
  }

  auto vbar = verticalScrollBar();
  if (!vbar || vbar->maximum() == vbar->minimum()) {
    return;
  }

  QRect cRect = this->cursorRect();
  QRect vRect = viewport()->rect();
  int targetCenter = vRect.center().y();
  if (m_centerCursor == CenterCursor::CenterOnBottom) {
    targetCenter = vRect.height() / 4 * 3;
    if (cRect.center().y() < targetCenter && cRect.top() > 0) {
      // No need to center the cursor.
      return;
    }
  }

  int offset = targetCenter - cRect.center().y();
  vbar->setValue(vbar->value() - offset);
}

bool VTextEdit::isViewportWidgetFocused() const {
  QWidget *focus = QApplication::focusWidget();
  if (!focus) {
    return false;
  }

  QWidget *vp = viewport();
  if (!vp) {
    return false;
  }

  // Interactive preview widgets are parented to the viewport; when one of
  // them has focus, scrolling to the text cursor would yank the view away.
  return vp != focus && vp->isAncestorOf(focus);
}

void VTextEdit::ensureBottomCursorMargin(int p_marginLines) {
  if (p_marginLines <= 0) {
    return;
  }

  auto *vbar = verticalScrollBar();
  if (!vbar || vbar->value() >= vbar->maximum()) {
    return;
  }

  const QRect cRect = cursorRect();
  const int lineHeight = qMax(1, fontMetrics().lineSpacing());
  const int limitY = viewport()->height() - p_marginLines * lineHeight;
  if (cRect.bottom() <= limitY) {
    return;
  }

  vbar->setValue(vbar->value() + (cRect.bottom() - limitY));
}

void VTextEdit::setCenterCursor(CenterCursor p_centerCursor) {
  if (m_centerCursor != p_centerCursor) {
    m_centerCursor = p_centerCursor;
    checkCenterCursor();
  }
}

void VTextEdit::setMaxContentWidth(int p_width) {
  m_maxContentWidth = p_width;
  updateContentWidthMargins();
}

int VTextEdit::maxContentWidth() const { return m_maxContentWidth; }

void VTextEdit::updateContentWidthMargins() {
  if (m_maxContentWidth <= 0) {
    const bool hadMargins =
        viewportMargins().left() != 0 || viewportMargins().right() != 0;
    setViewportMargins(0, 0, 0, 0);
    if (hadMargins) {
      syncDocumentPageWidthToViewport();
    }
    return;
  }

  // Available width = current viewport width + existing left/right margins
  // (because viewport width is already reduced by any previous margins).
  const auto margins = viewportMargins();
  const int availableWidth =
      viewport()->width() + static_cast<int>(margins.left()) + static_cast<int>(margins.right());

  // Geometry not ready yet (startup / tab not shown / splitter shuffle). Keep
  // current margins and wait for a later resizeEvent rather than clearing them.
  if (availableWidth <= 0 || !isVisible()) {
    return;
  }

  const int totalMargin = availableWidth - m_maxContentWidth;

  int left = 0;
  int right = 0;
  // Apply 20px minimum threshold per side (40px total minimum).
  if (totalMargin >= 40) {
    left = totalMargin / 2;
    right = totalMargin - left;
  }

  if (margins.left() == left && margins.right() == right) {
    return;
  }

  setViewportMargins(left, 0, right, 0);
  // setViewportMargins does not re-run QTextEdit::resizeEvent against the new
  // viewport width when only margins changed — force pageSize to match.
  syncDocumentPageWidthToViewport();
}

void VTextEdit::syncDocumentPageWidthToViewport() {
  QTextDocument *doc = document();
  if (!doc || lineWrapMode() == QTextEdit::NoWrap) {
    return;
  }

  const int width = viewport()->width();
  if (width <= 0) {
    return;
  }

  // Match QTextEditPrivate::relayoutDocument().
  const QSizeF newSize(width, -1);
  if (doc->pageSize() != newSize) {
    doc->setPageSize(newSize);
  }
}

void VTextEdit::setExpandTab(bool p_enable) { m_expandTab = p_enable; }

bool VTextEdit::isTabExpanded() const { return m_expandTab; }

void VTextEdit::setAutoBracketsEnabled(bool p_enable) { m_autoBracketsEnabled = p_enable; }

void VTextEdit::setTabStopWidthInSpaces(int p_spaces) {
  Q_ASSERT(p_spaces > 0);
  m_tabStopWidthInSpaces = p_spaces;

  if (m_spaceWidth < 0.001) {
    m_spaceWidth = QFontMetricsF(font()).horizontalAdvance(QLatin1Char(' '));
  }

  setTabStopDistance(m_spaceWidth * m_tabStopWidthInSpaces);
}

int VTextEdit::getTabStopWidthInSpaces() const { return m_tabStopWidthInSpaces; }

void VTextEdit::setSpaceWidth(qreal p_width) {
  m_spaceWidth = p_width;

  setTabStopDistance(m_spaceWidth * m_tabStopWidthInSpaces);
}

bool VTextEdit::handleKeyTab(QKeyEvent *p_event) {
  if (isReadOnly()) {
    return false;
  }

  const int modifiers = p_event->modifiers();
  bool handled = false;

  emit preKeyTab(modifiers, &handled);

  if (handled) {
    return true;
  }

  if (modifiers == Qt::NoModifier) {
    bool shouldIndentBlock = false;
    auto cursor = textCursor();
    if (cursor.hasSelection()) {
      shouldIndentBlock = true;
    } else {
      auto block = cursor.block();
      if (!TextEditUtils::isEmptyBlock(block) &&
          TextEditUtils::fetchIndentation(block) == cursor.positionInBlock()) {
        // Cursor at the first non-space of block.
        shouldIndentBlock = true;
      }
    }

    if (shouldIndentBlock) {
      TextEditUtils::indentBlocks(this, !m_expandTab, m_tabStopWidthInSpaces, true);
    } else {
      // Insert Tab or spaces.
      if (m_expandTab) {
        cursor.insertText(QString(m_tabStopWidthInSpaces, QLatin1Char(' ')));
      } else {
        cursor.insertText(QStringLiteral("\t"));
      }
      setTextCursor(cursor);
    }

    return true;
  }

  return false;
}

bool VTextEdit::handleKeyBacktab(QKeyEvent *p_event) {
  if (isReadOnly()) {
    return false;
  }

  const int modifiers = p_event->modifiers();
  bool handled = false;

  emit preKeyBacktab(modifiers, &handled);

  if (handled) {
    return true;
  }

  if (modifiers == Qt::ShiftModifier) {
    TextEditUtils::indentBlocks(this, !m_expandTab, m_tabStopWidthInSpaces, false);
    return true;
  }

  return false;
}

bool VTextEdit::canInsertFromMimeData(const QMimeData *p_source) const {
  bool allowed = false;
  bool handled = false;
  emit const_cast<VTextEdit *>(this)->canInsertFromMimeDataRequested(p_source, &handled, &allowed);
  if (!handled) {
    return QTextEdit::canInsertFromMimeData(p_source);
  } else {
    return allowed;
  }
}

void VTextEdit::insertFromMimeData(const QMimeData *p_source) {
  bool handled = false;
  emit insertFromMimeDataRequested(p_source, &handled);

  if (!handled) {
    insertFromMimeDataOfBase(p_source);
  }
}

void VTextEdit::insertFromMimeDataOfBase(const QMimeData *p_source) {
  auto cursor = textCursor();
  if (cursor.hasSelection() && p_source->hasText() && (!acceptRichText() || !p_source->hasHtml()) &&
      replaceTextInProjection(cursor, p_source->text())) {
    setTextCursor(cursor);
    return;
  }
  QTextEdit::insertFromMimeData(p_source);
}

QMimeData *VTextEdit::createMimeDataFromSelection() const {
  QMimeData *mimeData = nullptr;
  // When there is an overridden selection (e.g. Vi visual mode, which is
  // inclusive of the character under the cursor), the visible QTextCursor
  // selection is off by one. Build the mime data from the overridden
  // selection so that context-menu copy matches the Vi yank.
  const auto &selection = m_selections.m_overriddenSelection;
  if (selection.isValid()) {
    mimeData = new QMimeData();
    // Preserve the rich flavour as well, matching what
    // QTextEdit::createMimeDataFromSelection() would provide.
    QTextCursor cursor(document());
    cursor.setPosition(selection.start());
    cursor.setPosition(selection.end(), QTextCursor::KeepAnchor);
    mimeData->setHtml(cursor.selection().toHtml());
    // QTextCursor::selectedText() encodes block boundaries as U+2029
    // paragraph separators; normalize them to newlines like the default
    // QTextEdit path does, so multi-line copies paste correctly.
    QString text = getSelectedText(selection);
    text.replace(QChar(QChar::ParagraphSeparator), QLatin1Char('\n'));
    mimeData->setText(text);
  } else {
    mimeData = QTextEdit::createMimeDataFromSelection();
  }
  emit const_cast<VTextEdit *>(this)->createMimeDataFromSelectionRequested(mimeData);
  return mimeData;
}

void VTextEdit::contextMenuEvent(QContextMenuEvent *p_event) {
  bool handled = false;
  QScopedPointer<QMenu> menu;
  emit contextMenuEventRequested(p_event, &handled, &menu);
  if (handled) {
    p_event->accept();
    if (menu) {
      menu->exec(p_event->globalPos());
    }
  } else {
    QTextEdit::contextMenuEvent(p_event);
  }
}

QVariant VTextEdit::inputMethodQuery(Qt::InputMethodQuery p_query) const {
  if (p_query == Qt::ImEnabled) {
    return isInputMethodEnabled();
  }

  return QTextEdit::inputMethodQuery(p_query);
}

void VTextEdit::setInputMethodEnabled(bool p_enabled) {
  if (m_inputMethodEnabled != p_enabled) {
    m_inputMethodEnabled = p_enabled;
    m_inputMethodDisabledAfterLeaderKey = false;
    m_leaderKeyReleaseCount = 0;

    m_navigationKeyCount = 0;
    m_navigationMode = false;

    resetInputMethod();
  }
}

void VTextEdit::resetInputMethod() {
  QInputMethod *im = QGuiApplication::inputMethod();
  im->reset();
  // Ask input method to query current state, which will call
  // inputMethodQuery().
  im->update(Qt::ImEnabled);
}

void VTextEdit::forceInputMethodDisabled(bool p_force) {
  if (s_forceInputMethodDisabled != p_force) {
    s_forceInputMethodDisabled = p_force;

    resetInputMethod();
  }
}

bool VTextEdit::isInputMethodEnabled() const {
  return m_inputMethodEnabled && !s_forceInputMethodDisabled;
}

bool VTextEdit::handleOpeningBracket(const QChar &p_open, const QChar &p_close) {
  if (isReadOnly() || !m_autoBracketsEnabled) {
    return false;
  }

  auto cursor = textCursor();

  // Wrap the selected text. 'text' -> '(text)'.
  const auto selText = cursor.selectedText();
  if (!selText.isEmpty()) {
    const auto newText = p_open + selText + p_close;
    cursor.insertText(newText);
    setTextCursor(cursor);
    return true;
  }

  if (p_open == QLatin1Char('\'') || p_open == QLatin1Char('"')) {
    // For ' and ", we only handle selection text.
    return false;
  }

  cursor.beginEditBlock();
  cursor.insertText(p_open);
  cursor.insertText(p_close);
  cursor.movePosition(QTextCursor::PreviousCharacter);
  cursor.endEditBlock();
  setTextCursor(cursor);
  return true;
}

bool VTextEdit::handleClosingBracket(const QChar &p_open, const QChar &p_close) {
  Q_UNUSED(p_open);

  if (isReadOnly() || !m_autoBracketsEnabled) {
    return false;
  }

  auto cursor = textCursor();
  if (cursor.hasSelection()) {
    return false;
  }

  const int pib = cursor.positionInBlock();
  const auto text = cursor.block().text();

  if (pib >= text.length()) {
    return false;
  }

  const auto curChar = text.at(pib);
  if (curChar != p_close) {
    return false;
  }

#if 0
    if (p_open == QLatin1Char('\'') || p_open == QLatin1Char('"')) {
        if (TextUtils::isEscaped(text, pib)) {
            return false;
        }
    }
#endif

  // Move cursor and no enter.
  cursor.movePosition(QTextCursor::NextCharacter);
  setTextCursor(cursor);
  return true;
}

bool VTextEdit::handleBracketRemoval() {
  if (isReadOnly() || !m_autoBracketsEnabled) {
    return false;
  }

  auto cursor = textCursor();
  if (cursor.hasSelection()) {
    return false;
  }

  const int pib = cursor.positionInBlock();
  const auto text = cursor.block().text();

  if (pib == 0 || pib >= text.length()) {
    return false;
  }

  const auto opening = text[pib - 1];
  if (matchingClosingBracket(opening) != text[pib]) {
    return false;
  }

#if 0
    // Check if the opening bracket is escaped.
    if (opening == QLatin1Char('\'') || opening == QLatin1Char('"')) {
        if (TextUtils::isEscaped(text, pib - 1)) {
            return false;
        }
    }
#endif

  auto removal = cursor;
  removal.movePosition(QTextCursor::PreviousCharacter);
  removal.movePosition(QTextCursor::NextCharacter, QTextCursor::KeepAnchor, 2);
  if (replaceTextInProjection(removal, {})) {
    setTextCursor(removal);
    return true;
  }

  cursor.beginEditBlock();
  cursor.deletePreviousChar();
  cursor.deleteChar();
  cursor.endEditBlock();
  setTextCursor(cursor);

  return true;
}

QChar VTextEdit::matchingClosingBracket(const QChar &p_open) {
  if (p_open == QLatin1Char('(')) {
    return QLatin1Char(')');
  } else if (p_open == QLatin1Char('[')) {
    return QLatin1Char(']');
  } else if (p_open == QLatin1Char('{')) {
    return QLatin1Char('}');
  }
#if 0
    else if (p_open == QLatin1Char('\'')) {
        return QLatin1Char('\'');
    }
    else if (p_open == QLatin1Char('"')) {
        return QLatin1Char('"');
    }
#endif

  return QChar();
}

bool VTextEdit::openLine(BlockInsertion p_placement, bool p_autoIndent) {
  Q_ASSERT(p_placement != BlockInsertion::Split);
  if (p_placement == BlockInsertion::Split || isReadOnly()) {
    return false;
  }

  if (p_autoIndent) {
    bool handled = false;
    emit openLineRequested(p_placement, &handled);
    if (handled) {
      return true;
    }
  }

  auto cursor = textCursor();
  cursor.clearSelection();
  const bool above = p_placement == BlockInsertion::Above;
  const auto indentation =
      p_autoIndent && above ? TextUtils::fetchIndentationSpaces(cursor.block().text()) : QString();
  cursor.movePosition(above ? QTextCursor::StartOfBlock : QTextCursor::EndOfBlock);
  cursor.beginEditBlock();
  cursor.insertBlock();
  if (above) {
    cursor.movePosition(QTextCursor::PreviousBlock);
    if (!indentation.isEmpty()) {
      cursor.insertText(indentation);
    }
  } else if (p_autoIndent) {
    AutoIndentHelper::autoIndent(cursor, !m_expandTab, m_tabStopWidthInSpaces);
  }
  cursor.endEditBlock();
  setTextCursor(cursor);
  return true;
}

bool VTextEdit::handleKeyReturn(QKeyEvent *p_event) {
  if (isReadOnly()) {
    return false;
  }

  auto modifiers = p_event->modifiers();
  // Remove KeypadModifier for Key_Enter.
  modifiers &= ~Qt::KeypadModifier;
  bool changed = false;
  bool handled = false;

  emit preKeyReturn(modifiers, &changed, &handled);

  if (handled) {
    return true;
  }

  if (!changed && modifiers != Qt::NoModifier) {
    // Shift+Return by default will insert a soft line within a block.
    // It will complicate things. Disable it by default.
    // Ctrl+Return by default will do nothing.
    return true;
  }

  auto cursor = textCursor();
  if (changed) {
    cursor.joinPreviousEditBlock();
  } else {
    cursor.beginEditBlock();
  }

  cursor.insertBlock();
  AutoIndentHelper::autoIndent(cursor, !m_expandTab, m_tabStopWidthInSpaces);

  cursor.endEditBlock();
  setTextCursor(cursor);

  emit postKeyReturn(modifiers);

  return true;
}

void VTextEdit::setLeaderKeyToSkip(int p_key, Qt::KeyboardModifiers p_modifiers) {
  m_leaderKeyToSkip.m_key = p_key;
  m_leaderKeyToSkip.m_modifiers = p_modifiers;
}

void VTextEdit::setNavigationModeKeysToSkip(int p_key, Qt::KeyboardModifiers p_modifiers,
                                            bool withLeaderKey) {
  m_navigationModeKeysToSkip.m_key = p_key;
  m_navigationModeKeysToSkip.m_modifiers = p_modifiers;
  m_navigationModeWithLeaderKey = withLeaderKey;
}
