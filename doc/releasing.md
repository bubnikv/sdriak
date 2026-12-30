# Release checklist

Date: 2026-12-30.

Copy the list into the release notes draft and tick it there. A step that was
not done is written down with its reason, not left out.

## 1. Decide

- [ ] Read `git log --oneline <last tag>..HEAD`. Is anything half-finished, or
  on by default that should not be?
- [ ] Go through [todo/open-checks.md](todo/open-checks.md). Crash fixes and
  changes to starting, stopping or saved settings are checked before the release.
  The other open items may ship; name the important ones under "Known untested".
- [ ] Pick the version: `X.Y.Z`, or `X.Y.Z-alpha`, `-beta`, `-rc` with an optional
  number. It must be higher than the last one on Google Play, in the order
  alpha < beta < rc < release.

## 2. Prepare the release commit

- [ ] `VERSION_STR` in [core/src/version.h](../core/src/version.h). Android and
  the file names take their version from it.
- [ ] [changelog-full.md](../changelog-full.md): upgrade notes first, then what
  was added, changed and fixed. A major release also goes into
  [changelog.md](../changelog.md).
- [ ] New libraries or contributors: `core/src/credits.cpp`, `readme.md`, and
  `scripts/generate_third_party_notices.py`, run again.
- [ ] `python scripts/check.py` passes.
- [ ] Push `master`. The whole build is green on every platform, and the last
  nightly sanitizer run is clean. Sanitizers and the architecture check do not
  stop a release by themselves.

## 3. Try the nightly build of that commit

Use the packages from CI, not a local build.

- [ ] **Windows:** start with an empty configuration, then with one from the last
  release. Play a local receiver and a network one, record, quit and start again.
- [ ] **Linux AppImage:** starts, plays, finds its modules.
- [ ] **macOS:** starts and plays; otherwise write "not tried".
- [ ] **Android phone:** update over the installed version, so that settings stay.
  Play over USB, unplug the receiver, lock and unlock, switch apps, rotate.
- [ ] **SDRIAK server:** a client of this version connects. If the protocol
  changed, the upgrade notes say so.

## 4. Release

- [ ] Annotated tag `v<VERSION_STR>` on the commit that was tried, then push the
  tag. CI refuses a tag that differs from `version.h`.
- [ ] The GitHub release has every platform, the signed APKs (arm, x86) and the
  `.aab`. Missing signing keys leave those out.
- [ ] alpha, beta and rc are marked as pre-release. Put the changelog entry
  above the generated notes.
- [ ] Upload the `.aab` to a Google Play test track first.

## 5. Afterwards

- [ ] After a few days, read the crash reports in Play Console and the new GitHub
  issues, then promote the Android build.
- [ ] Remove the checks that were seen working from `open-checks.md`, and add the
  ones the release raised.
- [ ] A published tag is never moved. A bad release gets a new version.
