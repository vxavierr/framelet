#include "hypr-ipc.hpp"

#include <QFileInfo>
#include <QProcess>
#include <QStandardPaths>
#include <chrono>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace HyprIpc {
namespace {

bool canUseDirectSocket(QByteArray &socketPathOut) {
  if (qEnvironmentVariableIsSet("FRAMELET_DISABLE_HYPR_SOCKET"))
    return false;
  if (qEnvironmentVariable("QT_QPA_PLATFORM") == QLatin1String("offscreen"))
    return false;
  const QByteArray sig = qgetenv("HYPRLAND_INSTANCE_SIGNATURE");
  if (sig.isEmpty())
    return false;
  // Never bypass a custom/stub `hyprctl` injected via PATH by tests.
  const QString hyprctlBin = QStandardPaths::findExecutable(QStringLiteral("hyprctl"));
  if (!hyprctlBin.isEmpty() &&
      !hyprctlBin.startsWith(QLatin1String("/usr/bin/")) &&
      !hyprctlBin.startsWith(QLatin1String("/usr/local/bin/")) &&
      !hyprctlBin.startsWith(QLatin1String("/bin/"))) {
    return false;
  }
  QByteArray runtime = qgetenv("XDG_RUNTIME_DIR");
  if (runtime.isEmpty())
    runtime = QByteArray("/run/user/") + QByteArray::number(::getuid());
  socketPathOut = runtime + "/hypr/" + sig + "/.socket.sock";
  return QFileInfo::exists(QString::fromLocal8Bit(socketPathOut));
}

bool formatWireCommand(const QStringList &args, QByteArray &wireOut) {
  if (args.isEmpty())
    return false;
  bool json = false;
  QStringList parts;
  parts.reserve(args.size());
  for (const QString &arg : args) {
    if (arg == QLatin1String("-j") || arg == QLatin1String("--json")) {
      json = true;
    } else if (arg.startsWith(QLatin1Char('-')) && parts.isEmpty()) {
      // Unknown flag (e.g. --batch, -i): let hyprctl handle it.
      return false;
    } else {
      parts << arg;
    }
  }
  if (parts.isEmpty())
    return false;
  QByteArray cmd = parts.join(QLatin1Char(' ')).toUtf8();
  if (json)
    wireOut = "j/" + cmd;
  else
    wireOut = "/" + cmd;
  return true;
}

bool sendSocketRequest(const QByteArray &socketPath, const QByteArray &wire,
                       QByteArray &output, int timeoutMs) {
  struct sockaddr_un addr{};
  if (static_cast<std::size_t>(socketPath.size()) >= sizeof(addr.sun_path))
    return false;
  const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  if (fd < 0)
    return false;

  addr.sun_family = AF_UNIX;
  std::memcpy(addr.sun_path, socketPath.constData(),
              static_cast<std::size_t>(socketPath.size()) + 1);

  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  auto remainingMs = [&]() -> int {
    const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                         deadline - std::chrono::steady_clock::now())
                         .count();
    return rem > 0 ? static_cast<int>(rem) : 0;
  };

  if (::connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) < 0) {
    if (errno != EINPROGRESS) {
      ::close(fd);
      return false;
    }
    pollfd pfd{fd, POLLOUT, 0};
    if (::poll(&pfd, 1, remainingMs()) <= 0) {
      ::close(fd);
      return false;
    }
    int soErr = 0;
    socklen_t len = sizeof(soErr);
    if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &soErr, &len) < 0 || soErr != 0) {
      ::close(fd);
      return false;
    }
  }

  // Write full command
  qsizetype written = 0;
  while (written < wire.size()) {
    const ssize_t n = ::send(fd, wire.constData() + written,
                             static_cast<std::size_t>(wire.size() - written),
                             MSG_NOSIGNAL);
    if (n > 0) {
      written += n;
      continue;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      const int rem = remainingMs();
      if (rem <= 0) {
        ::close(fd);
        return false;
      }
      pollfd pfd{fd, POLLOUT, 0};
      if (::poll(&pfd, 1, rem) <= 0) {
        ::close(fd);
        return false;
      }
      continue;
    }
    ::close(fd);
    return false;
  }

  // Read full response until EOF (cap at 16 MiB for safety)
  output.clear();
  char buf[16384];
  constexpr qsizetype kMaxResponse = 16 * 1024 * 1024;
  for (;;) {
    const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
    if (n > 0) {
      if (output.size() + n > kMaxResponse) {
        ::close(fd);
        return false;
      }
      output.append(buf, static_cast<qsizetype>(n));
      continue;
    }
    if (n == 0) {
      ::close(fd);
      return true;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      const int rem = remainingMs();
      if (rem <= 0) {
        ::close(fd);
        return false;
      }
      pollfd pfd{fd, POLLIN, 0};
      const int pr = ::poll(&pfd, 1, rem);
      if (pr <= 0) {
        ::close(fd);
        return false;
      }
      continue;
    }
    if (errno == EINTR)
      continue;
    ::close(fd);
    return false;
  }
}

bool callSubprocess(const QStringList &args, QByteArray &output, int timeoutMs) {
  QProcess p;
  p.start(QStringLiteral("hyprctl"), args);
  if (!p.waitForFinished(timeoutMs)) {
    p.kill();
    p.waitForFinished(100);
    output.clear();
    return false;
  }
  if (p.exitStatus() != QProcess::NormalExit || p.exitCode() != 0) {
    output.clear();
    return false;
  }
  output = p.readAllStandardOutput();
  return true;
}

} // namespace

bool tryDirect(const QStringList &args, QByteArray &output, int timeoutMs) {
  QByteArray sockPath;
  QByteArray wire;
  if (canUseDirectSocket(sockPath) && formatWireCommand(args, wire)) {
    return sendSocketRequest(sockPath, wire, output, timeoutMs);
  }
  return false;
}

bool call(const QStringList &args, QByteArray &output, int timeoutMs) {
  if (tryDirect(args, output, timeoutMs))
    return true;
  return callSubprocess(args, output, timeoutMs);
}

QByteArray query(const QStringList &args, int timeoutMs) {
  QByteArray out;
  return call(args, out, timeoutMs) ? out : QByteArray();
}

} // namespace HyprIpc
