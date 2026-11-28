# CopperMine Windows launcher

Extract both launcher files to a folder and open `CopperMine.cmd`. Use
**Switch channel** to choose Preview. **Choose ISO and play** opens a file
picker. Use CopperMine's Input settings to assign a controller or the
keyboard. The launcher keeps CopperMine's settings, including the latest
disc selection and controller bindings, across updates and rollbacks.
The launcher uses its own profile in `%LOCALAPPDATA%\CopperMineLauncher`.

On Play the launcher checks for an update and verifies the Windows ZIP
and firmware against the SHA-256 digests and sizes in the GitHub release
manifest. If the download fails, Play uses the installed build when
available. **Roll back** selects the other retained build for the channel
and pauses automatic updates until **Resume updates** is selected.

The optional command-line switches are `-Channel Stable|Preview`,
`-Action Launch|Update|Rollback|Resume` and `-Iso "C:\Games\Game.iso"`
(with Launch). Stable is initially selected. A channel switch in the menu
persists across invocations.

## Publishing Preview

The Preview workflow builds both Windows architectures and the
disc-enabled firmware from the same Git SHA. It publishes a GitHub
pre-release tagged `preview-<run>-<attempt>` when the `preview` branch
is pushed or the workflow is dispatched. The launcher selects that feed
separately from GitHub's latest stable release.
