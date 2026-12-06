# Folder sync from Mac to Android

Beam copies a Mac folder into a locally selected Android folder. Pair both devices
first. Initial and subsequent runs use the same profile.

1. On Android, open **Settings → Folder sync destinations…**. Enter a name such
   as **obsidian**, select the paired Mac, then choose a folder in device storage.
   Beam remembers the system folder grant. Keep reception running.
2. On Mac, open **Folder Sync**. Pick a source folder, select the Android device,
   and enter the same destination name. Save the profile.
3. Choose **Preview** to see what would change or **Sync now** to transfer. For
   Obsidian, use the same folder as a vault in **Device storage** on Android.

The CLI and Mac app share the same profile store and paired devices. For example:

    beam sync set obsidian \
      --source "/Users/septimo/Documents/Obsidian Vault" \
      --peer phone --target obsidian \
      --exclude '.obsidian/' --exclude '.trash/' --exclude '**/.DS_Store'
    beam sync run obsidian --dry-run
    beam sync run obsidian

Use your actual vault path and paired alias. Supply all settings when updating a
profile with `beam sync set`. `beam sync list` lists the saved profiles.
`beam sync run` exits with status 1 for conflicts or transfer errors and status
130 for local cancellation. Use `--timeout SECONDS` and the Android receiver
timeout setting if the receiver needs more time to verify large files.

## Filters

Rules match case-sensitively against source-relative paths with forward slashes.
A trailing slash selects a subtree. `*` matches within a path component and
a standalone `**` component can span zero or more directories. For example,
`--include '**/*.md'` selects notes at any depth. Repeat `--include` to allow
additional types such as `**/*.png`, and repeat `--exclude` to skip other files
or folders. Exclusions win. Beam skips `.git` directories at any depth by default,
including when a file inside matches an include rule. With an empty allow list,
Beam includes all eligible regular files. The example exclusions are optional.
Including the attachments that notes link to preserves those links in the Android
vault.

Beam copies regular files and creates their parent directories as needed.
The per-file maximum is 4 GiB. Each run supports up to 50,000 manifest entries
and 16 MiB of manifest metadata.

## Updates and recovery

- Beam sends only files that are new or changed. An identical Android file can be
  adopted on an applied run. A preview does not update the sync record.
- If an Android file differs from the last verified version or was deleted on
  Android, Beam reports a conflict. Review the two versions and make them match
  before the next run. A differing pre-existing file also counts as a conflict.
- Removing a source file or excluding it on a later run leaves the Android copy
  in place. Renaming a source file offers the new name and keeps the previous one.
- Each file is verified and committed individually. Rerun the same profile
  after an interruption. Beam recovers a pending update when the receiver starts
  or the next sync runs. Use **Settings → Folder sync destinations…** to see the
  paths of pending or previous versions. A file manager that shows hidden items
  can access those versions.
- Close other editors during a run if they actively rewrite files in the target.
  Android's document provider exposes separate rename operations, and another
  app can briefly see the old path disappear during publication.
