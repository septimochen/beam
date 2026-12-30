# Configuration

Desktop apps and CLI transfer commands read `~/.config/beam/config` at startup.
A missing file uses built-in defaults. Create the folder/file yourself if needed:

```ini
# One setting per line; comments occupy their own line.
receive_folder = "~/Downloads/Beam"
listen_port = 4269
discovery = true
timeout_seconds = 30
```

`receive_folder` must be a quoted absolute path or begin with `~/`. It must
already exist and pass the normal receive-directory safety checks. Config does
not create it. Omit this setting to use the desktop's remembered folder, or
`~/Downloads` when none is remembered. The desktop app and CLI create the default Downloads folder if missing. The CLI
displays its selected receive directory on stderr when reception starts.

`listen_port` is 1–65535. `discovery` accepts `true`/`false` and controls receiver
LAN advertisement. Disabling it omits the generated hostname from new pairings.
Authentication stays the same. See [LAN hostnames](discovery.md#lan-hostnames). `timeout_seconds` is 1–86400
and bounds individual transfer waits. Continuous CLI receivers wait indefinitely
for a peer; `--once` also applies the timeout to that wait. Connectivity checks are capped at five
seconds per wait. Defaults are 4269, true, and 30 respectively.

Explicit command-line options override the corresponding configured value.
CLI folder priority is `--output`, config, then `~/Downloads`. Desktop folder
priority is `--output`, config, the remembered folder, then
`~/Downloads`. The folder picker remembers its selection for launches without a
configured override. `--no-discovery` always disables advertisement. Restart the
app or CLI receiver after editing the file. Duplicate/unknown keys, invalid values, unreadable files, NULs,
and files larger than 16 KiB fail with an error. No environment expansion, includes,
shell commands, keys, certificates, or trust records belong in this file.

If you change a listen port, update this device's saved endpoint on its peers.

Android uses **Settings** with the same default port and timeout. Received files
save automatically to shared **Downloads**, after verification in temporary private
staging. No storage permission is required. Stop transfers, reception, and checks
before changing network settings. Settings survive relaunch; receive completion
messages do not. **Retry saving** appears only for unsaved verified files and
retries saving them to Downloads. Android has no desktop discovery backend or `~/.config` location.
