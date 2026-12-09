# Deletion and invalidation matrix

What each local action reaches. A redaction is a server event; everything else
here is local state. Lightning never claims to erase a copy someone else made.

| Action | Timeline | Local search | Kept media | Export file | Server |
|---|---|---|---|---|---|
| Redaction of a message | row becomes a deleted marker | row removed; the id is kept in the redaction tombstone list | cached bytes stay until the cache is trimmed or cleared | already-written files are outside Lightning's reach | the server redacts the event; other clients and federated copies may keep it |
| Redaction of an edit | falls back to the previous valid edit | falls back to the original or an earlier edit; the redacted edit never reappears while its tombstone is held | an edited attachment falls back to the earlier file | falls back to the previous valid edit | same |
| Clear kept media | unchanged | unchanged | every `*.media`/`*.partial` file the module wrote is removed; files it cannot remove are reported and the rest stay removed | unchanged | no request |
| Forget a room | room leaves the list | the room's rows go when the action calls the index's forget path; leaving a room alone keeps its rows | unchanged until trimmed or cleared | unchanged | membership is unchanged |
| Remove an account | its rooms close | its index file goes with its store directory | its store and cache directories go with the account | unchanged | session is signed out on the server |

## Policies that are tested

* **Redaction tombstones are bounded at 50,000 event ids.** A writer that meets
  a redacted event after the redaction is skipped. Once the list is full,
  eviction is by an unordered primary-key query, so a very old tombstone may be
  dropped while a late writer still holds that event: the next sweep re-derives
  the row from the event cache, and the redacted edit is still excluded by the
  redaction the sweep sees. Tested by `aRedactionSeenBeforeItsMessageStillWins`
  and the cross-projection fixture below.
* **A stale source never resurrects a redacted edit.** Search, the saved
  preview and a walked export re-read the original's relations and ignore the
  redacted replacement. Tested by the `redacted winning edit` and
  `redacted original` cases in `rust/src/derived_fixtures.rs`, consumed by
  search, media history, export and the saved preview.
* **A clear reports what it did.** `mediafiles::clear_report` keeps the count
  and bytes of files it removed and counts the ones it could not remove, so a
  partial failure is visible and the same action can be retried. Tested by
  `a_file_that_cannot_be_removed_is_reported_and_the_rest_still_clears`.
* **An exported file is not local state.** A redaction cannot retract a file
  the user saved elsewhere, so Lightning makes no such claim; the encrypted-
  room export notice already warns that copies live outside the app.

The visible row wording is owned by the timeline contract; this file only
records which copies each action invalidates.
