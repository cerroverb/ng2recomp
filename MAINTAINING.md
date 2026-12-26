This fork publishes 64-bit ARM Linux builds of gamboozino/ng2recomp from the branch aarch64-linux. The ARM build itself is upstream (packaging/aarch64, gamboozino/ng2recomp#82). Upstream merged the sysroot download fix (#224) and the release archive (#225, packaging/aarch64/build.sh now writes NinjaGaiden2-linux-arm64.tar.gz) but does not publish ARM builds itself, because its maintainer has no ARM device to check them on. So this fork publishes them. It is kept for as long as ng2recomp is the best way to play Ninja Gaiden II on ARM Linux, or until RenGII is released.

The release job is .github/workflows/fork-release.yml ("ARM release" in the Actions tab). Every hour it checks whether gamboozino/ng2recomp has a release newer than this fork's latest. If so, it merges that tag into aarch64-linux, keeps this fork's own .github/workflows, runs the native code generation and shader translation on an x86-64 runner, cross-compiles with packaging/aarch64/build.sh and publishes NinjaGaiden2-linux-arm64.tar.gz as release <tag>.<revision>. Run it by hand (Run workflow) with revision 2, 3 and so on for a fork-only update, or with publish off to build only.

Secrets it needs.

- ASSETS_DEPLOY_KEY, a read-only deploy key for the private repository cerroverb/ng2-private-assets, which holds the game's default.xex and Title Update 3's default.xexp that the build needs. They come from the user's own copy of the game and are never published. A new maintainer needs a private repository of their own with files from their own copy, a deploy key for it, and that repository's name in the workflow.
- The job's own GITHUB_TOKEN pushes the merge and publishes the release.

Past breaks and their fixes. The job runs by itself most weeks. These are the times it needed a fix by hand, with the commit on aarch64-linux that fixed it. A new break is usually one of these kinds.

- 2026-11-14. First runs on GitHub. Patch paths and FFmpeg headers for the native configure (d730a4c, de24692).
- 2026-11-23. Upstream moved the SDK, XenosRecomp and plume to git submodules. The job now builds them from the submodules (024ad27).
- 2026-11-24. ports.ubuntu.com began answering 403 to Python's default User-Agent, so the sysroot download failed. Fixed with a User-Agent (0341844, upstream since #224).
- 2026-12-06. Upstream rewrote its history from v0.9.6 on, so merging its tags failed. The fork rejoined upstream's new history (ba897b7) and fetches tags with --force (ec54acf).
- 2026-12-16. The merge changed upstream's .github/workflows/ci.yml, and GitHub refuses that push from the job's token. The job now keeps this fork's own workflows (46e68b8).
- Two other failed runs (2026-11-26 and 2026-12-03) were push errors that passed on the next run with no change.

The fork's own files are .github/workflows, this file and updater/ (ng2-updater, ported from MHGU Recomp's updater), which packaging/aarch64/build.sh builds. Everything else is upstream's, so a merge of an upstream release can only conflict in packaging/aarch64/build.sh. The optional Claude Code repair step has never run.

Merging a conflict by hand. When the job fails with "Merge conflict", clone this repository, check out the release branch named above, run `git fetch https://github.com/gamboozino/ng2recomp.git --tags`, then `git merge <the new upstream tag>`. Resolve the files git lists, keeping both upstream's changes and this fork's platform changes, commit, push the branch, and start the workflow again from the Actions tab (Run workflow). The job sees the tag is already merged and goes on to build and publish.

The optional secret CLAUDE_CODE_OAUTH_TOKEN lets the job try that merge, and one repair of a failed build, automatically with Claude Code. It is not needed. Without it the run simply fails on a conflict and waits for the merge by hand described above.

Switching the job off. `gh workflow disable fork-release.yml -R cerroverb/ng2recomp` stops it, and `gh workflow enable` starts it again. Delete the secrets with `gh secret delete NAME -R cerroverb/ng2recomp` if the job is retired for good.

Maintainers wanted. If you would like to take this fork over, open an issue here.
