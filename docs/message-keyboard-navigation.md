# Message keyboard navigation

Keyboard shortcuts can be rebound in Settings → Keyboard shortcuts.
Sequences below are the defaults; Shift is written when required.

## Focus compose

Ctrl+L (`composer.focus`) focuses the active Markdown or rich-text
message editor without changing the draft or reply/edit target. It
does nothing when compose is hidden, read-only, or a thread owns
the keyboard. The quick switcher keeps its keyboard focus while open.

## Select and reply

| Default | Action ID | Behavior |
| --- | --- | --- |
| Ctrl+Shift+Space | `timeline.selectLatestMessage` | Jump to and select the latest message. |
| Ctrl+Shift+W | `timeline.resumeMessageSelection` | Resume selection in the current viewport. |
| K | `timeline.olderMessage` | Select the older message. |
| J | `timeline.newerMessage` | Select the newer message. |
| U | `timeline.halfPageUp` | Immediately scroll up half a viewport. |
| D | `timeline.halfPageDown` | Immediately scroll down half a viewport. |
| R | `timeline.reply` | Reply to the selected message and focus compose. |
| Ctrl+C | `timeline.copyMessageText` | Copy the selected message bodies, without sender or time. |
| Shift+C | `timeline.copyMessages` | Copy the selected messages with sender and time. |

Both copy actions work on one selected message or a range extended with
Shift+K/J in a room or thread. Output follows timeline order regardless of
selection direction. The bodies-only format puts a blank line between
messages. Copying text selected in the editor or by dragging across messages
still uses that text selection.

The plain letters (lowercase k/j/u/d/r, nvim style) run only while the room
timeline itself has focus, which a click on the timeline gives it. No text
field is involved, so typing is unaffected: the message editor never receives
them, and the composer keeps every ordinary typing and formatting shortcut.
They shadow no global or composer binding, which is why they are bare keys:
Ctrl+K (quick switcher) and Ctrl+U (people panel) stay what they are while the
timeline has focus. `R` is also the message menu's Reply accelerator, but that
exists only while the menu is open and owns focus, so the two never meet.
The message menu's own keys (R, T, E, S, Ctrl+C, Shift+C, C, U, I, V, F) are
rebindable in their own "Message menu" scope: one key each, never shared
with another menu item, free to repeat a global or selection key.
Capital letters need an explicit Shift modifier in the stored sequence.

Message selection refuses keys that move focus or navigate: Tab, Shift+Tab,
F6, Shift+F6, Return/Enter, the arrows, Backspace, Escape and Space (with no
modifier or Shift only). The resume shortcut is Ctrl+Shift+W because every
Alt+letter types a character on some Mac layout and every other
Ctrl+Shift+letter is taken.

Tab and arrow navigation can instead focus an individual message row;
that existing row focus keeps its own actions. Room timeline selection
remains outlined while active, but selection shortcuts do not act on it
when an individual row has focus.
Use Ctrl+Shift+W to return to message selection before replying with R.
Redacted messages, local echoes, call cards and room-activity rows are
skipped as reply targets. Rebind any action in Settings if you prefer a
different arrangement.

Half-pages move the viewport, retaining the selected message only while
it intersects the viewport. After paging, the first older-message key selects the newest visible
message; the first newer-message key selects the oldest visible message.
That first key does not scroll or skip a message. Subsequent keys step
through messages, moving the viewport only as needed to expose them.

Ctrl+L, an explicit click or focus traversal into compose, and Escape end
room message selection and remove its outline. Ctrl+Shift+W can resume its
former target during the same room visit when it is still visible, otherwise
it selects the newest visible message without jumping away. Drafts and
reply/edit targets survive this round trip; replying to another selected
message changes the reply target. Sending, jumping to the newest messages
or scrolling away from the selection (including scrolling back to the live
edge) also discards the Resume target.

Only an active selection, not the same-visit Resume target, is remembered
when leaving a conversation. With Selected message when available, returning
to the room lands at that active selection; otherwise it falls back to the
previous position or the latest messages if the reader left following them.
Automatic composer focus on return does not end the saved selection. Show
the message selection outline when returning controls whether it is outlined
immediately; Ctrl+Shift+W explicitly resumes it in either case.

Existing Page Up/Page Down, jump-to-start/end, Space/Shift+Space and
composer caret behavior remain available. Escape keeps its contextual
dismissal behavior and never closes the open room; use Ctrl+Shift+W to resume
selection without cancelling a reply.

## Activity, the quick switcher and Settings

The Activity Center is a modal dialog; the quick switcher is a modal
popup. Settings is an in-shell screen. All three use these actions,
listed under **Dialogs** in Settings → Keyboard shortcuts:

| Default | Action ID | Behavior |
| --- | --- | --- |
| Ctrl+K | `dialog.previousItem` | Select the previous item or Settings section. |
| Ctrl+J | `dialog.nextItem` | Select the next item or Settings section. |
| Ctrl+C | `dialog.close` | Dismiss the current surface or Settings layer. |

Activity focuses its list on opening. In the switcher, selection moves
while the query keeps focus, including in command mode. The shortcuts
scroll the selected row into view and stop at the ends of the list.
They apply only inside these surfaces; main-window and timeline
bindings can reuse the same combinations.

Copying selected query text takes priority over closing: Ctrl+C copies
while text is selected, and closes when nothing is selected. A rebound
close action such as Alt+L closes directly. Arrows, Enter, Tab and Escape
keep their existing behavior. Use a single combination with Ctrl, Alt
or Super for these actions; plain letters stay available for searching.

In Settings, previous/next follow the visible sidebar sections and stop
at either end. Search filtering hides sections from this navigation.
Tab and Shift+Tab still move between individual controls. The close action
uses the existing Escape behavior: clear the search, close an inline
picker, leave a content editor, then return to the room. Selected-text
Copy, shortcut capture and nested popups keep their own key handling.

Settings also offers six unbound actions under **Settings navigation**:
`settings.previousPage`, `settings.nextPage`,
`settings.previousSubsection`, `settings.nextSubsection`,
`settings.halfPageUp` and `settings.halfPageDown`. Subsection
navigation immediately reveals the heading's controls and focuses its
sidebar link, without requiring Space or Enter. It skips headings whose
controls are hidden, opens a collapsed outline, and stops at either end.
A search query is cleared to reveal the current page before jumping.

For example, to use Tab for pages and Ctrl+J/K for subsections:

```ini
[shortcuts]
settings.nextPage=Tab
settings.previousPage=Shift+Tab
settings.nextSubsection=Ctrl+J
settings.previousSubsection=Ctrl+K
settings.halfPageUp=Ctrl+U
settings.halfPageDown=Ctrl+D
```

These Settings-only overrides take priority over shared dialog navigation.
Tab/Shift+Tab replace ordinary focus traversal only when explicitly bound
to page actions; resetting them restores the normal Tab behavior. The
Activity and quick-switcher bindings remain independent. Half-page actions
scroll the controls viewport immediately without moving focus or switching
pages. Page Up/Down retain their existing full-page behavior. Ctrl+, focuses
the Settings search field (`app.openSettings`).

## Cursor blinking

Settings → Appearance → Motion and time offers **Disable cursor
blinking**. It takes effect immediately in text inputs, including the
Markdown, rich-text and thread composers. The default is off, which
leaves Qt's system cursor timing in control. Turning it on requests a
steady cursor; turning it off removes that override. The preference is
stored on this device, independently of the active account.

On Linux, the QSettings file is normally
`~/.config/MatrixClient/matrix-client.conf`; in the Flatpak it is
`~/.var/app/org.lightning_matrix.Lightning/config/MatrixClient/matrix-client.conf`.
Quit Lightning before editing it. For example, this disables blinking and
spells out the default timeline selection/reply keys:

```ini
[ui]
disableCursorBlink=true

[shortcuts]
composer.focus=Ctrl+L
dialog.previousItem=Ctrl+K
dialog.nextItem=Ctrl+J
dialog.close=Ctrl+C
timeline.selectLatestMessage=Ctrl+Shift+Space
timeline.resumeMessageSelection=Ctrl+Shift+W
timeline.olderMessage=K
timeline.newerMessage=J
timeline.halfPageUp=U
timeline.halfPageDown=D
timeline.reply=R
```

Qt's stored `K`, `J`, `U`, `D` and `R` mean lowercase letters without Shift.
Existing account-specific shortcut overrides take precedence over
this global fallback; use Settings → Keyboard shortcuts to update
the active account's bindings. Keep account/device/keyring records
local rather than replacing the whole settings file with an example.

Ctrl+Shift+Space goes through the timeline's own jump-to-latest bookkeeping
(live edge exposed, follow-latest saved, read receipts re-evaluated), with
the row window bounded so a distant jump does not instantiate the skipped
history.

Selecting latest also saves follow-latest intent for the room, so
returning after messages arrive shows the new latest message. Leaving
the room scrolled into history instead restores its historical view.

## Thread panel

While the thread panel holds a thread, `composer.focus`,
`timeline.selectLatestMessage` and `timeline.resumeMessageSelection` act on
the panel (its composer, its reply list), and the reply list takes the same
message-selection bindings (`timeline.olderMessage`, `timeline.newerMessage`,
`timeline.halfPageUp`, `timeline.halfPageDown`, `timeline.reply`). Under the
inline Thread style (Settings > Appearance) thread replies are rows of the room
timeline, so the room bindings reach them directly.
