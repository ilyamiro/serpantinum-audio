### 0.4.2

- fix: move streams onto the sink only once the output path is up and restore them when it breaks

### 0.4.1

- fix: process audio in-graph with pw_filter so dynamic quantum changes do not drop out
- ci: pin workflow actions to commit SHAs

### 0.4.0

- feat: add a cava-compatible spectrum visualizer subcommand

### 0.3.1

- fix: keep voice chat apps off the sink so screen shares do not echo the call

### 0.3.0

- fix: follow the session manager's default output when a device disappears

### 0.2.0

- feat: route app streams onto the sink instead of becoming the default output

### 0.1.0

- build: add a Nix derivation
- ci: build on Ubuntu 24.04, whose PipeWire has the buffer API the daemon uses
- feat: PipeWire audio processor with equalizer, stereo tools, dynamics and dynamic EQ
