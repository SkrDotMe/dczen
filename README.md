# dczen

A calm focus timer for the Linux terminal, written in plain C. A large clock counts down
periods of work and the breaks between them, and tells how the weeks have been. It needs
nothing but libc.

![A period of work](screenshots/clock.png)

![The weeks](screenshots/weeks.png)

- **A clock that is easy to look at.** The digits are as large as the window allows and have
  smooth edges. With `c` it shows only the minutes.
- **Work and breaks.** 25 minutes of work, 5 of rest, and after four rounds a break of 15. All
  of these can be changed.
- **The weeks.** Every day of a week, and all weeks one below the other.
- **It goes on when dczen is closed**, and [dcos](https://github.com/SkrDotMe/dcos) shows on its
  panel what is left.
- **Light.** It wakes once a second and sends only what changed.

## Build

You need a C compiler and make.

```sh
make
sudo make install          # optional, installs to /usr/local
```

This also installs the manual (`man dczen`) and the completion for bash. `make static` builds one
file, `dczen-static`, that runs on any Linux with the same processor architecture.

## Usage

```sh
dczen                      # the clock; Space starts it
dczen -w 50 -b 10          # other lengths, this time only
```

| Key | |
|---|---|
| `Space` | start, pause, go on |
| `n` | end this period and begin the next one |
| `x` | stop, and begin again from the first round |
| `+` `-` | a minute more or less. Before the start the length is kept in the settings, and after it only this period changes |
| `w` `Tab` | the weeks, or back to the clock. `↑` `↓` choose a week |
| `c` | seconds, or only minutes |
| `m` | sound at the end, or none |
| `t` | theme. `Enter` keeps it for dczen, `s` for all dc programs |
| `?` | help |
| `q` | quit; the clock goes on |

A click on the clock starts and pauses it, and one on the line of today shows the weeks.

The dots below the clock are the rounds: done, going on and to come. When a break ends, dczen
waits for you; `auto_work = yes` begins the work at once. After two hours without a clock the rounds
begin from the first one.

### From scripts and shortcuts

```sh
dczen toggle               # start or pause; also start, pause, skip and stop
dczen status               # Work until 14:35, 12:40 left
dczen status --json
dczen weeks 4              # the last four weeks as a table
```

`status` ends with 0 when a clock runs and with 1 when not.

## Good to know

- **Closed.** dczen has no process in the background. When a period ends while dczen is closed,
  nothing rings, but the period is counted when dczen or one of its commands (other than `status`
  and `weeks`) is run the next time.
- **Sleep.** Work waits while the machine sleeps, and a break does not. If the machine is started
  again during work, the clock is stopped and that period is not counted, since nobody knows how much
  of it was worked. In WSL the clock goes on, because WSL turns its machine off when its last window
  is closed.
- **What is counted.** A period of work that was completed, and the minutes of one that was ended
  before its time, if there were at least one. Only the completed ones are in the number of
  periods. Pauses are not work. A period belongs to the day on which it began.
- **Many at once.** Two dczen show the same clock.

## Settings

They are in `~/.config/dczen/config`, and [config.example](config.example) has all of them. The
theme, the background, the colors, the mouse and `ascii` come from the settings that the dc programs
share, `~/.config/dc/config`, if you have made that file.

In a tab of [dcos](https://github.com/SkrDotMe/dcos) dczen has the theme of dcos and changes with it,
also when you chose that for dcos only. If dczen has a theme of its own, it keeps that; `t`, `shared`
and `Enter` take it off.

## Files

| File | |
|---|---|
| `~/.config/dczen/config` | settings |
| `~/.local/share/dczen/log` | what has been worked, a line for each period |
| `~/.local/state/dczen/now` | the clock |

`XDG_CONFIG_HOME`, `XDG_DATA_HOME` and `XDG_STATE_HOME` are followed. A line of the log has the
beginning, the seconds worked, and `full` or `part`:

```
2026-12-31T09:12:05+0200 1500 full
```

You can edit it: remove a line, or add one that you forgot.

## Tests

**You can skip this** if you only use dczen. `make test` needs python3, tmux and the libraries of
AddressSanitizer and UndefinedBehaviorSanitizer (`libasan` and `libubsan` on Fedora, part of
`build-essential` on Debian and Ubuntu). The tests use home folders of their own under `/tmp`.

## License

[MIT](LICENSE)
