# GitHub, releases & site

Detail for [`AGENTS.md`](../../AGENTS.md).

## Every PR must be linked to an issue — `Closes #N` will NOT do it

**Hard rule: link the PR to its issue in the GitHub *Development* panel (right sidebar → gear →
pick the issue). A closing keyword in the body is not a substitute and does not work here.**

GitHub creates the linked-issue relationship from a closing keyword only when the PR targets the
repo's **default branch**. This repo's default is `master` and essentially every PR targets
`develop`, so `Closes #N` here creates **no link at all** — not merely "no auto-close".

Measured 2026-08-20: PRs #537/#539/#542/#544/#545/#547 all carried `Closes #N`; every one
reported `closingIssuesReferences: []`. Only #546, linked by hand in the UI, had a real link. It
went unnoticed because timeline cross-references still appear — the issue looks connected while
its Development panel stays empty, so the issue never shows which release/pre-release tag
contains the work (that tag is the whole reason to link).

- Check: `gh pr view N --json closingIssuesReferences --jq '.closingIssuesReferences | length'`
  — `0` = unlinked.
- **There IS a public API** — `addCloseIssueReferences` ("Adds one or more pull requests as
  manually linked closing references on an issue"), idempotent. An earlier revision of this file
  said "Web UI only; don't burn time on a GraphQL mutation", which was wrong and cost every new PR
  a red check for a step that cannot be done until after the PR exists.

  ```bash
  scripts/pr-link-issue.sh <pr-number> [issue-number] [--repo owner/name]
  ```

  With no issue number it scans the PR body for a tag. Safe to re-run: already-linked is a no-op.
- **Normal flow: tag the PR body, CI links it.** `.github/workflows/pr-issue-link.yml` runs on
  `opened/edited/reopened/synchronize/labeled/unlabeled/ready_for_review`, finds the tag, and
  creates the link. Accepted tags (case-insensitive):

  ```
  Closes #123    Fixes #123    Resolves #123    Refs #123
  <!-- link-issue: #123 -->     (invisible in the rendered body)
  ```

  The hidden comment form wins over the keyword forms, so a PR can discuss one issue in prose and
  link a different one deliberately. The keywords still do nothing on GitHub's own side here —
  they are markers for this job.
- Forgot the tag at creation? **Edit the description.** `edited` re-runs the job and it links then;
  no need to push a commit. The job checks out the BASE ref, never the PR head, because it runs
  `pull_request_target` with a write token.
- **`pull_request_target` is blocked by default.** Since 2026-12-02 GitHub refuses that event on
  public repositories unless a repository Actions policy allows it. The policy "Allow
  pull_request_target for metadata-only PR workflows" (Settings > Actions > Policies) allows it for
  exactly four files: `pr-issue-link.yml`, `labeler.yml`, `warn-pr-base.yml` and
  `close-referenced-issues.yml`. A new workflow on that event, or one of those four gaining a second
  trigger, ends as `startup_failure` with no jobs until a repository admin adds it to the policy
  (`gh api repos/libretro/virtualjaguar-libretro/actions/policies`). The API reports only "workflow
  file issue"; the real reason is the annotation on the run's web page. A blocked run cannot be
  re-run: fire a new event (edit the PR description).
- Genuinely issue-less PR → add the `no-issue` label.
- Still close the issue by hand when the PR merges (keywords don't fire on `develop`).

## GitHub Copilot PR reviews

- List unresolved threads: `gh api graphql -f query='{repository(owner:"libretro",name:"virtualjaguar-libretro"){pullRequest(number:N){reviewThreads(first:30){nodes{id isResolved comments(first:1){nodes{id author{login} body}}}}}}}'`
- Inline reply: `gh api -X POST repos/libretro/virtualjaguar-libretro/pulls/N/comments/<REST_ID>/replies -f body="..."` — parent is the REST `id` from `gh api .../comments`, NOT the GraphQL `PRRC_*` id (404s).
- Resolve thread: `gh api graphql -f query='mutation { resolveReviewThread(input: {threadId: "PRRT_..."}) { thread { isResolved } } }'`.
- Always reply AND resolve when addressing feedback — an open thread after a fix is noise.
- **Do NOT trigger Copilot reviews.** `gh pr comment N --body "@copilot review"` bills per token
  since 2026-06-01 and spawns a coding-agent session; `kimi-review.yml` already reviews every PR
  to `develop`/`master` automatically. Use only when a second opinion is worth the spend, and say
  why in the PR.
- Repo-level Copilot instructions: `.github/copilot-instructions.md` (input on every request —
  keep short). Depth goes in `.github/prompts/*.prompt.md` (loads only when invoked).
- Review bots CodeRabbit/Copilot/Cursor all need a libretro-org App install we cannot do; every
  PR push spends Kimi quota; `@kimi review` needs the workflow on master.

## Branching (GitFlow)

Branch new work off **`develop`** (integration branch); `master` is release-only (tagged
commits, hotfix/release merges). PRs targeting `master` get auto-warned by
`.github/workflows/warn-pr-base.yml` — retarget to `develop` unless source is `hotfix/*` or
`release/*`. Full flow in `docs/release-process.md`. **Branch off `libretro/develop`, not local
`develop`** (local can be stale).

## Release process (GitFlow)

Full detail in `docs/release-process.md`. Quick reference:

**Nightlies:** a push to `develop` waits 10 minutes (debounce in `release.yml`'s `guard` job; a newer
push cancels the sleeping run, so a burst of merges builds once), then runs the 16-platform matrix and
replaces the rolling nightly prerelease (tag **`nightly-build`**; the channel and file names stay
`nightly`) + its pinned tracking issue. Gated on *compiling*, not on the
test suite — don't call nightlies "CI-verified". The tag sits outside the `v*` filter so it
can't trigger a real release. `release/**` pushes publish the rolling `release-candidate` prerelease
the same way (package files there keep the `prerelease` label). **Never delete a rolling release that
reports `immutable: true`** — GitHub then refuses its tag name for good (how the tags `nightly` and
`prerelease` were lost, 2026-12-07); `docs/release-process.md`, "Immutable releases".

Cutting a release:

1. `git checkout develop && git checkout -b release/vX.Y.Z`
2. Bump version (all must match): `Makefile` → `CORE_BASE_VERSION := vX.Y.Z`;
   `dist/info/virtualjaguar_libretro.info` → `display_version = "vX.Y.Z"`;
   `src/core/version_fallback.h` → `#define CORE_BASE_VERSION "vX.Y.Z"` (used when the generated
   `src/core/version.h` is absent). `bash scripts/check-info-version.sh` checks all three (#734).
3. Release notes: `docs/RELEASE_NOTES_vX.Y.Z.md` (template: `docs/RELEASE_NOTES_v2.3.0.md`) —
   highlights, bug fixes, perf, testing, known issues, stats (`git diff --shortstat
   vPREV..HEAD`), downloads, maintainers.
4. Verify: `make clean && make -j…` clean, `make test` passes, `strings *.dylib | grep vX.Y.Z`.
   Also regenerate both boot matrices on the corpus machine and gate the tag on
   `python3 -I test/tools/matrix_diff.py <prev-tag copy> <regenerated>` (exit 1 = backward row =
   blocked; not runnable in CI) — `docs/release-process.md` §1.
5. Commit: `chore: bump version to vX.Y.Z, add release notes`.
6. Push + PR: `git push -u libretro release/vX.Y.Z` then `gh pr create --base master`.
7. After merge to master: tag `vX.Y.Z` and push — `release.yml` builds 16 platforms + publishes.
8. Back-merge: `git checkout develop && git merge master && git push libretro develop`.
9. libretro-super: PR updating `dist/info/virtualjaguar_libretro.info` there.

Don't: tag before the PR merges to master; put new features on a release branch (bug fixes only);
forget the back-merge (step 8) or develop diverges from the tagged version string.

Signing and provenance (#1151/#1152): after the builds, `release.yml`'s `stage` job writes and
minisign-signs `SHA256SUMS.txt` and attests every file; `verify-signatures` (macOS runner,
`scripts/release/verify.sh`) then checks each asset against its expected signing state, strict on
tags and `release/**`, warn-only on `develop`, and the per-artifact table goes into the release body.
Windows signatures are required when the Azure Artifact Signing secrets and variables are
configured. To prove a change to this pipeline,
dispatch `release.yml` on the branch with **Dry run** ticked (builds everything, publishes nothing).
Key setup: `app/packaging/README.md`, "Signed checksums" / "Signed AppImages".

Savestate version policy: one bump per release (all in-flight changes share the version);
develop breakage OK.

## Publishing virtualjaguar.org

GitHub Pages serves **https://virtualjaguar.org/** from this repository.
The Pages workflow builds site pushes from the triggering commit on `develop`.
Scheduled runs start on `master` and explicitly check out `develop` so they
cannot republish an earlier release's URLs. Use the same source for a manual deploy:

```bash
gh workflow run pages.yml --repo libretro/virtualjaguar-libretro --ref develop
```

The direct-update publisher dispatches the same workflow and branch after
publishing feeds. The IndexNow listener runs on master after successful develop
or master deployments. A missing cache initializes the baseline by submitting all
current pages. Later runs include changed pages and removals from the previous
snapshot. Check the domain assignment before changing the target:

```bash
gh api repos/libretro/virtualjaguar-libretro/pages --jq .cname  # virtualjaguar.org
gh api repos/Provenance-Emu/virtualjaguar-libretro/pages --jq .cname  # jaguar.provenance-emu.com
```

Verify the public canonical URL, sitemap and robots file after deployment:

```bash
curl -fsSL https://virtualjaguar.org/ | grep 'rel="canonical"'
curl -fsSL https://virtualjaguar.org/sitemap.xml | grep '<loc>'
curl -fsSL https://virtualjaguar.org/robots.txt | grep '^Sitemap:'
```

Local preview from a develop checkout: `python3 scripts/build_site.py`
→ `_site/`; `scripts/check_site.py` asserts canonical/`og:url`/sitemap/robots agree with
`SITE_BASE` (override `VJ_SITE_BASE`).

## Roadmap

Planning lives in GitHub milestones (pinned issue #371), never in md files.

## What runs on a push to `develop`

Only `release.yml` (the nightly), plus path-filtered publishers (`pages.yml`,
`jaguar-toolchain-image.yml`, `crowdin_source_upload.yml`). C/C++ CI, App, Regression, Acid,
Installer, JaguarDemos, Microbench, Jaguar toolchain and Cheat import run on PRs (into `develop`,
`master`, or `release/**`) and on pushes to `master` / tags; they no longer re-run on the squash-merge
commit because the PR already ran them. Consequence: two PRs that are each green but conflict
semantically are caught by the next PR's CI (or by the nightly build, for compile errors), not by a
post-merge run. To test a develop tip by hand, dispatch `c-cpp.yml` / `app.yml` / `acid-test.yml` /
`regression-test.yml` / `jaguar-demos.yml` / `microbench.yml` / `jaguar-toolchain.yml` / `cheat-import.yml` with the branch set
to `develop`. Cache note: caches written on a PR ref are not shared with other PRs; PRs restore from
`develop` and `master`, so after this change the Tier-1 ROM / vasm / miniretro caches are only
refreshed by master pushes or such a dispatch.

## Dedicated Studio validation runners

These repository runners have only their custom label. They run under the
non-admin `gha` account. Each repository variable must equal `on` to opt in.

| Variable | Label | Work |
|---|---|---|
| `VJ_STUDIO_MAC` | `vj-studio-macos-arm64` | Native arm64 core, app, SwiftPM, regression and unsigned develop iOS/tvOS builds |
| `VJ_STUDIO_LINUX` | `vj-studio-ubuntu24-x64` | Core and package planning, package metadata and template validation, GCC and Clang x64 tests, regression and JaguarDemos smoke |

Only upstream master/develop pushes and dispatches and same-repo PRs outside
`release/` use the new labels. The release workflow only routes its unsigned
develop Apple cross-builds and eligible package metadata. Keep tags, release
branches, Intel Mac, 32-bit, Docker SDKs, Ubuntu 22.04 packaging, signing,
notarization, attestations and publishing hosted. The opt-ins are independent
of the legacy runner below. Keep the legacy switch off and temporary overrides
unset for hosted fallback. Disable either opt-in before maintenance. Jobs already
queued retain their labels, so drain or restore the runner before switching it off.

The native service lives in `~/actions-runner/vj-ci-mac` (check with
`./svc.sh status`). The Linux listener runs as ubuntu inside the persistent
`vj-ci-linux` Apple container, Ubuntu 24.04 amd64 under Rosetta, with no host
folder mounts. A user LaunchAgent starts the container on login. Use
`container system start`, `container list -a`, `container start vj-ci-linux`
and `container logs vj-ci-linux` for recovery. Do not delete it for a restart.
The guest has GCC/G++, Clang, Git, GitHub CLI, Python, Ruby, ImageMagick and zstd preinstalled.
GCC 13 under Rosetta can abort in return_token with a parallel Make jobserver.
Use serial Make for self-hosted Linux x64 GCC validation to retain production LTO,
including when a replacement runner uses a different name with the same label.
Verify GitHub reports both runners online before enabling routing.

Package metadata includes the template checks. The release ARM Windows job
downloads the staged files once and tests both native and emulated installers
in sequence with separate evidence directories.

## Mac Studio Windows ARM runner

A headless Windows 11 ARM64 VM (QEMU + HVF, `gha` account, `~gha/vj-winarm`) can take the two
test-only Windows ARM jobs of `app-package.yml`: the arm64 row of `windows-smoke` and
`windows-emulated-smoke`. Its only label is `vj-winarm`. Each job gets its own one-job registration
and a throwaway copy of a clean disk. Jobs go there only while the repository variable
`VJ_WINARM_RUNNER` is `on`, and only from the refs and events of the dedicated Studio runners above.
Fork PRs, tags, release branches (PRs from or into them too) and every job that builds, signs or publishes stay on GitHub's
runners. If the VM is offline while the variable is `on`, the jobs queue: delete the variable to go
back to `windows-11-arm`.

## Legacy Mac Studio self-hosted runner

A repo-level runner labelled `self-hosted, studio, vj` (macOS arm64, Xcode, Homebrew, non-admin
user) takes the heavy macOS jobs: macOS rows of `c-cpp.yml` (incl. SwiftPM build), `app.yml`,
`regression-test.yml`, and the unsigned iOS/tvOS rows of the develop nightly in `release.yml` (not `release/**`, not tags). It is used **only** when
`github.event_name` is `push`, `schedule` or `workflow_dispatch`, or a `pull_request` whose
`head.repo.full_name == github.repository` (same-repo PR). Fork PRs always use `macos-latest`, and
no `pull_request_target` workflow may ever run there. Not routed (stay hosted): jobs that sign or
notarize (`release.yml` macOS rows, `app-package.yml`, `chdman-tools.yml`; `app.yml` skips its
sign step on the Studio via `runner.environment`), anything on a `v*` tag or `release/**` (whose compile-only cores C/C++ CI reuses), `installer.yml`,
`librashader.yml`, Intel/Rosetta runners. Kill switch: set the repository variable
`VJ_STUDIO_RUNNER` to `off` and all of it falls back to `macos-latest` with no code change. Runner `studio-virtualjaguar` (labels
`self-hosted,macOS,ARM64,studio,vj`) is registered; the repo requires approval for all external
contributors' workflows. Studio prerequisites: Xcode, cmake, ninja, imagemagick, swift. If the runner is
offline, macOS jobs queue until it returns (or set the kill switch). It coexists with `VJ_TEMP_RUNNERS`,
which only remaps lightweight ubuntu jobs.

## Temporary CI runners

`VJ_TEMP_RUNNERS` is an optional repository variable containing a JSON object with
a `refs` allowlist and mappings from hosted labels to private runner labels.
Only listed Git refs use those mappings in opted-in jobs. The C/C++ Linux x86-64
rows and Linux test workflows also honor the `ubuntu-latest` mapping for trusted
events; fork PRs and `pull_request_target` keep GitHub-hosted runners. A matching
runner must actually provide Ubuntu x86-64, including Docker for SDK containers;
the macOS/ARM Studio runner cannot serve these jobs directly.
For example, temporarily map `refs/pull/1096/merge` to a uniquely labelled Linux VM.
Keep the VM isolated from host folders and remove its registration and mapping
after validation. Already-created jobs retain their runner labels; the mapping
applies when GitHub creates a new job or reruns the workflow.

Absent refs or labels keep their original GitHub-hosted runners. Leave the variable unset normally. A temporary release
runner must use a unique custom label with default labels disabled, preserve the
requested OS/architecture, and be removed together with the variable after its
checks finish. Do not map Ubuntu 22.04 packaging jobs onto Ubuntu 24.04: that would
change the supported glibc floor.

## Shared production core builds

For same-repository `release/**` PRs with a merge tree identical to the release head,
C/C++ CI shares ten compile-only production builds from the exact-head Release push run:
macOS Intel, WASM, four Android ABIs, iOS, tvOS, Vita and Switch. Other PRs, forks,
manual runs and integration-branch pushes keep the full compiler matrix. The configurations
live in `.github/ci/core-matrix.json`; a Ruby workflow-contract check rejects mismatched
compiler/SDK/architecture settings before any rows are omitted.

The eight native C/C++ matrix rows, GCC/Clang differences, MSVC checks, coverage,
ASan/UBSan, clang-tidy and production -> `TEST_EXPORTS=1` -> production mode-switch
coverage stay independent. Compile-only fallback builds use the same `RELEASE_DEBUG_INFO=1`
configuration as Release (adds debug information to the optimized production build).
Android's compile-definition and selected-SIMD-object assertions run through
`scripts/build-ndk-ci.sh` in both workflows. Compile-only Mach-O production exports are
checked before Release uploads a shared binary.

Release retains an unstripped `ci-core-<platform>` intermediate before packaging/signing.
`BUILD.json` records the exact commit, platform, filename, production ABI setting and
SHA-256. C/C++ CI requires successful production jobs, both raw and distributable artifact
groups, and verifies the downloaded metadata/checksums before retaining all ten original
C/C++ artifact names. Failed, cancelled, skipped, stale, missing or mismatched evidence
cannot make the shared check green. The hosted waiting job does not occupy the temporary
runner needed by Release metadata jobs.

These intermediates have 14-day retention and are explicitly excluded by **both** release
publishers' staging filters. Shipped binaries, split debug archives, their names and checksum
collection remain unchanged. The C/C++ artifact aliases retain their normal artifact retention.
The shared core verifier and shared app-package verifier must both pass before merging a
release PR that uses these routes; a configured skip of duplicate build rows is not sufficient.

## Recovering a release and reusing completed checks

Build/test checkpoints are keyed by the lane's declared source files, its workflow job commands,
shared workflow inputs, non-secret build options, runner image and `CI_CHECKPOINT_EPOCH`.
Changing a signing action leaves the unsigned Windows build checkpoint valid. Packaging and
signing run against the restored install trees, and the final signature gate verifies the resulting
packages. Changing a compiler command, source file, test or pinned dependency invalidates its lane.

Checkpoints cover the native C/C++ and app test matrices, release core compilation, unsigned
Windows install trees, macOS/Linux/Flatpak packages and graphics qualification. Each restored
output is checked against its saved SHA-256 inventory. The original commit/run/attempt appears in
the job summary and `checkpoint-origin-*` artifacts. Compiled core metadata includes
`built_from_sha` alongside the commit whose unchanged inputs were validated for this run.
Failed checks do not produce complete checkpoints. GL progress is written atomically after each
completed preset, and cancellation cleanup can preserve an incomplete checkpoint. A failed GL shard can preserve individual
passing preset results under the same input key. Its next attempt rechecks the plain launch and
retries failed or missing presets. Timed-out macOS launches also get one serial retry after the
parallel workers finish, with the original log retained. Changed GL inputs invalidate those results.

For GL qualification, Release also discovers the previous runs on the same release branch. A
later tag can import matching GL evidence from that branch's artifacts across GitHub cache ref
boundaries. The source run must belong to this repository's Release workflow, its checkpoint key
must match, and both archive digests and the individual restored file hashes must verify. This
also allows a failed overall workflow to retain its independently passing shader checkpoints.

Caches remain subject to GitHub branch scoping and eviction. A missing cache runs the checks.
Set or change the repository variable `CI_CHECKPOINT_EPOCH` to require a fresh baseline, including
when deliberately refreshing external toolchains or test resources. Lightweight source validation,
sanitisers, signature verification and installer qualification retain their independent checks.

Two manual recovery paths use the workflow revision on the selected branch.

```sh
# Run the updated verifier on the original staged bytes and attestations.
# The existing build artifacts remain the inputs to this check.
gh workflow run release.yml --ref YOUR_FIX_BRANCH -f verification_run=SOURCE_RUN_ID

# Build, sign if requested, package and qualify only Windows.
gh workflow run app-package.yml --ref YOUR_FIX_BRANCH \
  -f platform=windows -f release_tag=dev -f sign=true
```

`platform` also accepts `macos`, `linux`, `flatpak` and `all`. A full release still requires all
platforms. `verification_run` performs a strict check of an existing trusted Release push run
and uploads the new signing table. It creates no release and performs no compilation.
The GL workflow's diagnostic dispatch uses an existing candidate for focused Windows ARM
emulation or macOS preset checks.

## Windows ARM64 core

Release/nightly cross-compiles `windows-arm64` with the SHA-256-pinned LLVM MinGW
UCRT toolchain on x64 Windows, which also supports the existing Azure signing action.
The DLL must be PE32+ ARM64 with the complete production libretro export surface and
no separate MinGW runtime DLL dependencies. A native `windows-11-arm` job loads the
signed DLL and renders the committed YARC ROM before staging. Native Clang/NEON
compilation is also retained in C/C++ CI. Split debug symbols ship alongside the core.

`Windows ARM64 core addendum` (`windows-arm-core.yml`) can build unchanged sources
from a published stable tag, sign on x64 and smoke-test on native ARM64. Its default
dispatch does not publish. With `sign=true,publish=true`, it verifies the original
release, preserves all existing payloads, adds the DLL/debug archive, re-signs the
complete checksums, attests the additions and updated checksum files, strictly checks
all assets, then updates downloads and release notes. Use this for missing-target
backfills instead of restarting all platforms.
