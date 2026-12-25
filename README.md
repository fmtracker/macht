# macht

Sends what your MPRIS players play to [femme](https://github.com/fmtracker/femme).

- Every 2 s it asks `playerctl` about all players. When a track starts or resumes it is sent as
  now-playing; now-playing is cleared when nothing plays and when macht exits.
- A track counts as played by femme's own rule: longer than 30 s, and played for half its length
  or 4 minutes (4 minutes if the length is unknown). Only time spent playing counts, so pauses,
  skips, seeks and suspend do not inflate it. A repeated track counts again.
- Only music: browsers, video players (mpv, VLC, Celluloid, ...), video files and tracks without
  artist or title are ignored.
- Only the first artist is sent, not the featured ones. playerctl joins artist lists with ", ",
  so for such tracks macht reads the list itself once per track with `dbus-send`; names like
  "Tyler, The Creator" stay whole. The same goes for the album artist.
- Plays are written to `~/.local/state/macht/queue.jsonl` (`$XDG_STATE_HOME/macht`) before they are
  sent, and retried with growing delays (2 s, 4 s, ... up to 5 min) while femme is down. Only one
  macht runs at a time.

## Setup

You need a femme API token. Sign in, then create one:

```sh
curl -X POST https://femme.example/v1/me/tokens \
  -H "Authorization: Bearer $SESSION_TOKEN" -H 'Content-Type: application/json' \
  -d '{"name":"macht"}'
```

Put the address and token in `~/.config/macht/env` (all service setups below read it):

```sh
mkdir -p ~/.config/macht
cat > ~/.config/macht/env <<'EOF'
FEMME_URL=https://femme.example
FEMME_TOKEN=paste-the-token-here
EOF
chmod 600 ~/.config/macht/env
```

## Configuration

| Variable | Flag | Meaning |
| --- | --- | --- |
| `FEMME_URL` | `-u`, `--url` | femme's address, required |
| `FEMME_TOKEN` | | the API token |
| `FEMME_TOKEN_FILE` | `-t`, `--token-file` | read the token from a file instead (agenix, sops, systemd credentials) |
| `MPRIS_ALLOW` | `-a`, `--allow` | players to accept even if denied, e.g. `mpv` |
| `MPRIS_DENY` | `-d`, `--deny` | more players to ignore |
| `MPRIS_VIDEO=1` | `--video` | send video files too |
| | `-v`, `--verbose` | log every track and request |

Lists are comma separated player names (as `playerctl -l` shows them), matched as case-insensitive
prefixes. `*` matches every player, so `MPRIS_DENY='*' MPRIS_ALLOW=spotify` sends only Spotify.
Flags override variables.

Logs go to stderr. macht exits 2 on bad configuration and 1 if another copy is already running.

## Building

```sh
direnv allow   # or: nix develop
make
make install PREFIX=~/.local   # or sudo make install
```

Without Nix you need a C compiler, `make`, and `playerctl`, `curl` and `dbus-send` (from dbus)
at runtime. `make PLAYERCTL=/path/to/playerctl CURL=/path/to/curl DBUS_SEND=/path/to/dbus-send`
bakes in absolute paths.

## Nix

The flake's package has the paths to `playerctl`, `curl` and `dbus-send` built in. Add it as an input:

```nix
inputs.macht.url = "github:fmtracker/macht"; # or "path:/where/you/cloned/macht"
```

Home Manager:

```nix
{ inputs, pkgs, ... }: {
  systemd.user.services.macht = {
    Unit.Description = "Send MPRIS plays to femme";
    Service = {
      ExecStart = "${inputs.macht.packages.${pkgs.stdenv.hostPlatform.system}.default}/bin/macht";
      EnvironmentFile = "%h/.config/macht/env";
      Restart = "always";
      RestartSec = 5;
    };
    Install.WantedBy = [ "default.target" ];
  };
}
```

NixOS, without Home Manager:

```nix
{ inputs, pkgs, ... }: {
  systemd.user.services.macht = {
    description = "Send MPRIS plays to femme";
    wantedBy = [ "default.target" ];
    serviceConfig = {
      ExecStart = "${inputs.macht.packages.${pkgs.stdenv.hostPlatform.system}.default}/bin/macht";
      EnvironmentFile = "%h/.config/macht/env";
      Restart = "always";
      RestartSec = 5;
    };
  };
}
```

With agenix or sops-nix, keep only `FEMME_URL` in the env file and set
`Environment = "FEMME_TOKEN_FILE=/run/agenix/femme-token"` (any path the user can read).

After switching: `systemctl --user status macht`, logs with `journalctl --user -u macht -f`.

## systemd

Install macht (see Building), then create `~/.config/systemd/user/macht.service`:

```ini
[Unit]
Description=Send MPRIS plays to femme

[Service]
ExecStart=%h/.local/bin/macht
EnvironmentFile=%h/.config/macht/env
Restart=always
RestartSec=5

[Install]
WantedBy=default.target
```

```sh
systemctl --user daemon-reload
systemctl --user enable --now macht
journalctl --user -u macht -f
```

Adjust `ExecStart` if you installed somewhere else. A user service already has the session bus
that MPRIS lives on; nothing else is needed.

## runit

runit has no user services by itself, so give your user a `runsvdir` (Void Linux's per-user
services). As root, replacing `you`:

```sh
mkdir -p /etc/sv/runsvdir-you
cat > /etc/sv/runsvdir-you/run <<'EOF'
#!/bin/sh
export USER=you HOME=/home/you
exec chpst -u "$USER:$(id -Gn "$USER" | tr ' ' ':')" runsvdir "$HOME/service"
EOF
chmod +x /etc/sv/runsvdir-you/run
ln -s /etc/sv/runsvdir-you /var/service/
```

As your user, create the service and its log:

```sh
mkdir -p ~/service/macht/log/main
cat > ~/service/macht/run <<'EOF'
#!/bin/sh
exec 2>&1
set -a
. "$HOME/.config/macht/env"
set +a
if [ -z "$DBUS_SESSION_BUS_ADDRESS" ]; then
  if [ -S "/run/user/$(id -u)/bus" ]; then
    export DBUS_SESSION_BUS_ADDRESS="unix:path=/run/user/$(id -u)/bus"
  elif [ -r "$HOME/.cache/dbus-address" ]; then
    export DBUS_SESSION_BUS_ADDRESS="$(cat "$HOME/.cache/dbus-address")"
  else
    sleep 5; exit 1   # no session yet; runsv tries again
  fi
fi
exec macht
EOF
printf '#!/bin/sh\nexec svlogd -tt ./main\n' > ~/service/macht/log/run
chmod +x ~/service/macht/run ~/service/macht/log/run
```

`macht` must be on the service's `PATH` (`/usr/local/bin` is); otherwise write its full path.
Logs are in `~/service/macht/log/main/current`; control it with `SVDIR=~/service sv status macht`.

MPRIS players live on your session bus. With elogind and a user bus at `/run/user/<uid>/bus`
this just works. If your session starts its own bus (`dbus-run-session`, `dbus-launch`), add
this to your session startup so macht can find it:

```sh
echo "$DBUS_SESSION_BUS_ADDRESS" > ~/.cache/dbus-address
SVDIR=~/service sv restart macht
```
