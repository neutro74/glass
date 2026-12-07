#!/bin/sh
# Builds glassd, installs it to ~/.local/bin and runs it as a user service with the desktop session.
set -e
cd "$(dirname "$0")/.."
cmake -S server -B server/build -G Ninja -DCMAKE_BUILD_TYPE=Release >/dev/null
cmake --build server/build --target glassd
install -Dm755 server/build/glassd "$HOME/.local/bin/glassd"
install -Dm644 deploy/glassd.service "$HOME/.config/systemd/user/glassd.service"
systemctl --user daemon-reload
systemctl --user enable glassd.service
systemctl --user restart glassd.service
echo "Key: $("$HOME/.local/bin/glassd" --key)"
