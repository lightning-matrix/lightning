# Message keyboard navigation

Keyboard shortcuts can be rebound in Settings → Keyboard shortcuts.
Sequences below are the defaults; Shift is written when required.

## Focus compose

Ctrl+L (`composer.focus`) focuses the active Markdown or rich-text
message editor without changing the draft or reply/edit target. It
does nothing when compose is hidden or a thread owns the keyboard; a
Vim Normal-mode composer takes focus and stays Normal. The quick
switcher keeps its keyboard focus while open.

## Select and reply

| Default | Action ID | Behavior |
| --- | --- | --- |
| Ctrl+Shift+Space | `timeline.selectLatestMessage` | Jump to and select the latest message. |
| Ctrl+Shift+W | `timeline.resumeMessageSelection` | Resume selection in the current viewport. |
| K | `timeline.olderMessage` | Select the older message. |
| J | `timeline.newerMessage` | Select the newer message. |
| Shift+K | `timeline.extendSelectionOlder` | Extend the range toward older messages. |
| Shift+J | `timeline.extendSelectionNewer` | Extend the range toward newer messages. |
| U | `timeline.halfPageUp` | Immediately scroll up half a viewport. |
| D | `timeline.halfPageDown` | Immediately scroll down half a viewport. |
| R | `timeline.reply` | Reply to the selected message and focus compose. |
| O | `timeline.jumpToRepliedMessage` | Follow the selected reply to its original message, like clicking its quote. |
| G | `timeline.showReplies` | Open the selected message's list of loaded replies, if it has any. |
| Ctrl+C | `timeline.copyMessageText` | Copy the selected message bodies, without sender or time. |
| Shift+C | `timeline.copyMessages` | Copy the selected messages with sender and time. |

Both copy actions work on one selected message or a range extended with
Shift+K/J in a room or thread. Output follows timeline order regardless of
selection direction. The bodies-only format puts a blank line between
messages. Copying text selected in the editor or by dragging across messages
still uses that text selection.

These plain-letter shortcuts run only while the timeline itself has
focus, which a click on the timeline gives it. No text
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
skipped as reply targets. O does nothing on a message without a reply quote.
It also works in the thread panel, using the thread's own navigation rather
than jumping into the room timeline. Rebind any action in Settings if you
prefer a different arrangement.

G opens the same **Replies** popup as clicking the count. It highlights the
first reply without jumping. Use **Up/Down** or the rebindable Dialogs
previous/next actions (**Ctrl+K/J** by default), **Home/End** to go to the
first/last reply, **Enter/Space** to jump, or **Escape** to close and return
focus. From the thread panel, G only lists quotes within that thread; in the
room timeline it does not list thread replies. **T** still opens a thread.
The **Replies popup** shortcut category can override the shared previous,
next, and close bindings for this popup alone. For example, bare **J/K**
there can coexist with the timeline keys. Shared **Activate** opens the
highlighted reply. **Escape** still closes the popup.

In **Settings → Chat → Replying**, **Select the destination after keyboard reply jumps**
moves the keyboard selection after O or a jump from the Replies popup.
**Skip the replies popup when there is only one reply** lets G jump directly
to that reply. Both are off by default and do not change mouse clicks.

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

## Work with a message range

Start on one selected message and use **Shift+J/K** to extend the range.
The first message stays the anchor; the message you move to is the active
end. This works in both room and thread timelines. Plain **J/K** moves to
one message again instead of extending the range.

- **R** replies only to the active end. For example, start on B and press
  **Shift+K** to include the older A: **R** replies to A, not to both
  messages. A Matrix reply has one target.
- **Delete** opens a confirmation for the active message only, even with
  a keyboard range. To delete a batch in a room, use **Select messages**
  in the message menu, then **Delete…** in the selection bar. **Delete
  messages…** in the bulk bar opens the batch confirmation.
- **Shift+C** (`timeline.copyMessages`) copies a range in conversation
  order with sender and time. **F** forwards the range as described below.

## Forward a range

With a message selected in a room timeline or thread, extend the selection
with Shift+K or Shift+J, then press F (`timeline.forwardMessage`). The bulk
Forward dialog shows how many eligible text messages will be copied (up to
50), in timeline order. It starts on **Just the message**; deliberately choose
**With original sender** to include the sender, room name and time. Attachments
still use single-message Forward. With no range, F opens the single-message
picker. Right-click multi-select is a separate mode.

Both pickers focus **Search rooms** on open. Search by words from the room
name, alias or ID, in any order. **Ctrl+J/K** (the rebindable Dialogs
next/previous actions) or **Down/Up** highlight a destination without
sending. With no highlight, **Previous** starts at the last result and
**Next** starts at the first. Typing a search highlights the first match.
**Focus text field** returns to room search at its caret. In
the bulk picker, **Ctrl+Space** checks or unchecks the highlighted room
without leaving search. **Enter**, **Activate** or **Submit** sends to all checked rooms,
or to the highlighted room if none are checked. In the single picker,
either sends to the highlighted room. If that room is even partly clipped,
the first press reveals the whole row without sending or checking it; press
again to act. Checked rooms stay selected even if scrolled away or filtered out.
Moving the mouse over a room hands the highlight back to the pointer.
The next navigation key steps from that room, but hover alone never picks
it as a send destination. A parked pointer does not take over when the
list scrolls. In the **Select messages** bar, **Submit** opens **Forward…**;
it does not send until you choose a destination in the picker.

In **Settings → Chat → Forwarding**, you can opt into including original
sender, room and time by default for bulk copies, or closing the bulk
dialog after every copy is confirmed sent. Both options are off by default.
Partial failures and unconfirmed copies still leave the results open.
**Dismiss** (**Ctrl+C** by default) closes either picker, or the bulk
results, unless a send is in progress. With search text selected, **Ctrl+C**
copies it instead. In the bulk picker, **Esc** still dismisses when not
sending.

## Activity, the quick switcher and Settings

The Activity Center is a modal dialog; the quick switcher is a modal
popup. Settings is an in-shell screen. Their shared shortcuts are listed
under **Settings → Keyboard shortcuts → Dialogs**:

| Default | Action ID | Behavior |
| --- | --- | --- |
| Ctrl+K | `dialog.previousItem` | Select previous item. |
| Ctrl+J | `dialog.nextItem` | Select next item. |
| Ctrl+C | `dialog.close` | Dismiss the current surface or Settings layer. |
| Unbound | `dialog.activate` | Activate the highlighted result, command or menu item. |
| Unbound | `dialog.submit` | Submit the primary action in a surface that supports it. |
| Ctrl+L | `dialog.focusInput` | Return focus to the text field without changing the query. |

Activity opens with its list focused. From search, **Next item** moves
focus to the first result and **Previous item** to the last. Down still
focuses the first result. **Focus text field** returns to search at
its existing caret, without selecting the text. The existing Find shortcut
(Ctrl+F by default) still focuses search and selects its text.

In Quick Switcher, **Previous item** and **Next item** step the highlight
while search keeps focus, including in command mode. They don't jump to
the first or last result just because the field is focused.

In Activity, moving through results with the keyboard shows an outline and
suppresses hover fill under a parked pointer. Moving the pointer over a row
shows the fill instead and makes that row the activation target. **Activate**
doesn't open a result that isn't highlighted. In Activity, Quick Switcher,
and Replies, shared **Activate** reveals an offscreen result before it can
open it on a second press.

A shared shortcut applies only in a surface that handles it. If a
surface has no text field, it ignores `dialog.focusInput`. In Activity's
options menu, previous/next and activate apply to the menu items, not the
Activity list. Dismiss closes the menu first and returns focus to its
button; pressing it again closes Activity. Main-window and timeline
bindings can reuse the same combinations.

Copying selected query text takes priority over closing: Ctrl+C copies
while text is selected, and closes when nothing is selected. A rebound
close action such as Alt+L closes directly. Arrows, Enter, Tab and Escape
keep their existing behavior. Use a single combination with Ctrl, Alt
or Super for these actions; plain letters stay available for searching.

In Settings, previous/next follow the visible sidebar sections and stop
at either end. Search filtering hides sections from this navigation.
Tab and Shift+Tab still move between individual controls. **Focus the
text field** and **Open Settings** (Ctrl+, by default) both reveal Settings
search and focus its existing caret. Settings has no shared Activate
action. Dismiss follows Escape: clear the search, close an inline picker,
leave a content editor, then return to the room. Selected-text Copy,
shortcut capture and nested popups keep their own key handling.

The message context menu uses shared previous/next, activate and dismiss.
Its own shortcuts win on overlaps: for example, with default bindings,
Ctrl+C runs Copy text there, not shared Dismiss.

The message Delete/Remove confirmation starts on **Cancel**. **Focus the
text field** moves to the optional reason. **Previous item** focuses Cancel
and **Next item** focuses Delete or Remove. **Activate** clicks only the
focused button; it does not delete from the reason field. **Submit the
primary action** confirms Delete or Remove without moving focus first, but
only while that final confirmation is open—even when **Cancel** has focus.
The confirmation shows the assigned key beside Delete or Remove; holding
it does not confirm. Ordinary Enter on Cancel still cancels. Selected
reason text still copies before dismissing.

In room and thread composers, **Previous item** and **Next item** move the
`:emoji` completion highlight without moving the caret. **Activate** inserts
the highlighted emoji without sending the message. **Dismiss** closes the
suggestions and leaves the draft and focus in the editor.

In the compact reaction picker, **Previous item** and **Next item** move
across the quick reactions and **More**. **Activate** highlights an item if
none is selected, then picks the highlighted emoji or expands **More** on a
separate press. In the expanded picker, the same keys move into
and through the emoji grid, **Activate** reacts with the highlighted cell,
and **Focus text field** returns to search. **Dismiss** closes the
skin-tone chooser first if it is open; a separate press closes the picker.
Reaction pickers do not have a **Submit** action. `Ctrl+Enter` does not react
unless you have assigned it to **Activate**.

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
timeline.jumpToRepliedMessage=O
timeline.showReplies=G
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
