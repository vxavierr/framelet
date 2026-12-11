#pragma once

#include <QByteArray>
#include <QStringList>

namespace HyprIpc {

/// Attempts a direct Hyprland Unix socket request only. Returns false without
/// spawning `hyprctl` when running offscreen, under a test stub, or if no
/// live Hyprland socket is reachable.
bool tryDirect(const QStringList &args, QByteArray &output, int timeoutMs = 1000);

/// Sends a Hyprland command directly over `$XDG_RUNTIME_DIR/hypr/$HYPRLAND_INSTANCE_SIGNATURE/.socket.sock`
/// when running against a real desktop Hyprland session (i.e. `hyprctl` resolves
/// to a system binary rather than a test stub on `PATH`). Otherwise falls back
/// transparently to `QProcess("hyprctl", args)`.
///
/// `args` uses the exact same syntax as `hyprctl` CLI (e.g. `{"-j", "monitors"}`,
/// `{"dispatch", "hl.dsp.submap(\"framelet\")"}`, `{"getoption", "decoration:rounding", "-j"}`).
bool call(const QStringList &args, QByteArray &output, int timeoutMs = 1000);

/// Convenience wrapper returning output bytes on success or empty on failure.
QByteArray query(const QStringList &args, int timeoutMs = 1000);

} // namespace HyprIpc
