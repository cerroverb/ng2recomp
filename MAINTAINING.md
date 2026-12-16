This fork publishes 64-bit ARM Linux builds of gamboozino/ng2recomp from the branch aarch64-linux. The ARM build itself is upstream (packaging/aarch64, gamboozino/ng2recomp#82). gamboozino/ng2recomp#224 asks upstream to attach the ARM archive to its own releases. Once it does, this job can be retired.

The release job is .github/workflows/fork-release.yml ("ARM release" in the Actions tab). Every hour it checks whether gamboozino/ng2recomp has a release newer than this fork's latest. If so, it merges that tag into aarch64-linux, keeps this fork's own .github/workflows, runs the native code generation and shader translation on an x86-64 runner, cross-compiles with packaging/aarch64/build.sh and publishes NinjaGaiden2-linux-arm64.tar.gz as release <tag>.<revision>. Run it by hand (Run workflow) with revision 2, 3 and so on for a fork-only update, or with publish off to build only.

Secrets it needs.

- ASSETS_DEPLOY_KEY, a read-only deploy key for the private repository cerroverb/ng2-private-assets, which holds the game's default.xex and Title Update 3's default.xexp that the build needs. They come from the user's own copy of the game and are never published. A new maintainer needs a private repository of their own with files from their own copy, a deploy key for it, and that repository's name in the workflow.
- The job's own GITHUB_TOKEN pushes the merge and publishes the release.

Merging a conflict by hand. When the job fails with "Merge conflict", clone this repository, check out the release branch named above, run `git fetch https://github.com/gamboozino/ng2recomp.git --tags`, then `git merge <the new upstream tag>`. Resolve the files git lists, keeping both upstream's changes and this fork's platform changes, commit, push the branch, and start the workflow again from the Actions tab (Run workflow). The job sees the tag is already merged and goes on to build and publish.

The optional secret CLAUDE_CODE_OAUTH_TOKEN lets the job try that merge, and one repair of a failed build, automatically with Claude Code. It is not needed. Without it the run simply fails on a conflict and waits for the merge by hand described above.

Switching the job off. `gh workflow disable fork-release.yml -R cerroverb/ng2recomp` stops it, and `gh workflow enable` starts it again. Delete the secrets with `gh secret delete NAME -R cerroverb/ng2recomp` if the job is retired for good.

Maintainers wanted. If you would like to take this fork over, open an issue here.
