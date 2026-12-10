# AI Orchestrator

A C++20 and Qt Quick desktop application for AI-assisted software work: plan a task, coordinate model workers, inspect proposed changes, verify the combined result, and explicitly approve what reaches your project.

The validated project-verification path is **C++ and Qt/QML projects on Windows using MSVC x64 and CMake presets**. Other language and build ecosystems are not release-validated.

Your workspace stays under your control. A model response is a proposal, not permission to modify files.

Version **1.1.0 is in preparation**. It adds same-computer OpenAI-compatible chat and agent sessions, explicit model-tool admission and free-price declarations, local request limits, and provider/model setup guidance. Its database schema is **79**. See the [changelog](CHANGELOG.md) and [1.1.0 upgrade and validation guide](docs/releases/1.1.0.md) for the tested scope, remaining release checks and update requirements. The [1.0.2 guide](docs/releases/1.0.2.md) remains the historical record of that release.

## Features

- **Multi-model workflows:** OpenAI and Anthropic adapters, same-computer OpenAI-compatible/local Chat Completions adapters, execution profiles, task planning and bounded worker scheduling. Local agent sessions require per-model tool admission. A deterministic Mock path supports development and tests.
- **Local provider controls:** connection/model-list checks, declared context and output limits, explicit Free pricing, configurable local request concurrency, and request-size advice. A successful connection check does not certify a model's capabilities.
- **Next-run drafts:** turn a goal and an existing Run's outcome into a model-proposed plan, review it, then confirm creation of saved drafts. You choose the execution configuration and launch each Run explicitly.
- **Reviewable changes:** file-level proposals, diffs, recorded verification findings, approval/rejection and explicit Apply.
- **Project readiness:** selected CMake preset checks, automatic child-process MSVC/Windows SDK environment setup, and persisted readiness that is reused while configuration inputs remain unchanged.
- **Persistent work:** projects, Runs, stages, chats, artifacts, proposals and project memory backed by SQLite and local file stores.
- **Usage visibility:** provider-turn diagnostics, recorded token usage, cost estimates with visible price completeness, configured execution budgets, and project totals that include stored memory compactions.
- **Compaction recovery visibility:** durable admission before memory-compaction requests, retained cancellation/failure accounting when persistence can be confirmed, and read-only details of unfinished protocols and startup recovery.
- **Desktop tools:** provider/model management, credentials, project context, chats, experimental comparisons and Run diagnostics.

## Download and launch

Get a published Windows portable binary ZIP from [Releases](https://github.com/justVladislav/AI_Orchestrator/releases). Source version 1.1.0 does not mean a 1.1.0 package has been published; use the version and verification report attached to an actual release.
Check the release label: a release candidate is marked as a pre-release. GitHub's automatic **Source code** archives are not executable packages.

1. Download `AIOrchestrator-<version>-win-x64.zip` and its `.sha256` file.
2. Compare the checksum with `Get-FileHash <zip-path> -Algorithm SHA256`.
3. Extract the **whole archive** into a new folder.
4. Launch `appUI_AI_Orchestrator.exe` from the extracted folder.
5. Check **Settings > Diagnostics > Application version**.

The portable application targets Windows 10 1809 or later / Windows 11, x64. It includes its Qt and C++ runtime libraries; you do not need Qt or Visual Studio just to open it. The executable is not code-signed, so Windows may show a SmartScreen warning.

Build tools and project-specific dependencies are needed separately when a Run must configure, build or lint your project.

## Try without an API key (Mock)

1. Create a project pointing to a disposable working folder.
2. Open **New Run**, leave **Run with real providers** unchecked, and enter a small test task.
3. Start the Run and inspect its stages and results. No provider/model setup or API key is required for this path.

Mock uses deterministic simulated responses, not a real AI model, and makes no billable provider requests. It demonstrates the workflow; it does not establish that a requested coding task or a real project build succeeds. Chat and provider connection tests are separate from this Mock path.

## First real-provider workflow

For a same-computer server, start with [Local models](#local-models-ollama); the API-credential steps below describe cloud providers.

1. In **Providers and Models**, add a provider, save its API credential, add a model and enable the provider/model you intend to use.
2. Create a project pointing to an existing working folder. Prefer a version-controlled project with a clean, understood baseline.
3. Choose an execution profile and model configuration. Enable real-provider execution only when you intend to make billable API calls.
4. Describe a small, verifiable change and start a Run. Inspect progress, planning diagnostics and any setup errors.
5. Review the proposed file changes and verification results. Approve and **Apply** only the changes you want.

Real-provider calls use your own account and may incur charges. Configured prices and displayed estimates are not a substitute for your provider's billing records.

A successful build or lint check is not proof that every requested behaviour is correct. Review the diff and exercise the changed feature.

### Local models (Ollama)

1. Install Ollama using its [Windows instructions](https://docs.ollama.com/windows), choose/download a local model suitable for your machine, and start Ollama yourself. AI Orchestrator does not install or start the server or download models. The Ollama Windows app normally serves its API at `http://localhost:11434`; its [OpenAI-compatible endpoint](https://docs.ollama.com/api/openai-compatibility) uses `/v1`.
2. In **Providers and models**, add a **Local runtime** provider. Use the Ollama address preset, `http://localhost:11434/v1`. A local Ollama server does not need an API key in this application. The **OpenAI-compatible** provider kind can be used for other same-computer Chat Completions servers; their support is not implied by the Ollama checks.
3. Use **Check connection** and inspect the returned models. This checks access to the model list; it does not prove that chat, tool calls, a configured context/output size or a price will work. A discovered model is not imported automatically: use **Add model** and enter its exact ID as reported by your server.
4. Enter **Context window** and **Max output** for that model. These are configured values, not measured capabilities. Max output entered in Add is saved. Configure the server's actual context separately; see Ollama's [local context configuration](https://docs.ollama.com/api/openai-compatibility#setting-the-local-context-size). The application does not change it for you.
5. Try a short Chat message with the selected provider/model. Chat does not require agent-tool admission. A successful answer establishes that chat worked for that configuration; it does not certify agent tools.
6. For a Run, reopen the saved model in **Edit model** and use **Allow agent tools for this model**. This is application-side admission with argument validation, not a server capability test. After changing the model ID, review admission again. Check the lead/worker models and their settings before queueing real execution.

**Price not set** means unknown, not free. Enter valid rates in Model pricing, or explicitly declare **Free** for a zero-priced model. Existing positive rates stay entered after upgrading. Follow-up planning needs known pricing; it does not treat unknown prices as zero. A **Local request limit** can bound simultaneous generation requests for a local server address/port. Its default is no additional limit; existing Run and transport bounds still apply.

Both Local runtime and OpenAI-compatible addresses are restricted to loopback (`localhost`, `127.0.0.1`, `[::1]`). This describes where the application connects, not the server's own network behaviour. Ollama can also route to cloud models through a local server; select a genuinely local model for local inference. See the [Ollama compatibility documentation](https://docs.ollama.com/api/openai-compatibility#models). LAN/remote servers and Ollama cloud routes are outside the local validation described here.

### Create Drafts from Chat

Use a conversation linked to an Active project and request exactly one `next-run-plan.v1` plan block. A valid response can offer **Create Run drafts…**. Review the proposed task and confirm draft creation; this saves drafts without creating or queueing a Run.

Open the draft in **New Run** and check its Task, project folder/workspace, lead/worker models, budgets and Parallelism before **Queue real run**. Draft defaults are not evidence that these values suit your model. Each proposal is reviewed and applied separately; there is no group Apply. Review each diff, approve it and inspect the workspace result before proceeding to another proposal. Rejecting a member of a verified Manifest set can block Apply of the remaining members.

### Plan the next Runs

1. From a completed Run, open **Plan next Run...**, describe the next goal, choose the planning model and how to split the work, and select any available file excerpts to include.
2. Review the quote and included context before authorising the paid planning call.
3. Review the returned plan, task boundaries, dependencies and any contracts. Confirm it to save the proposed **Drafts**.
4. Open a draft in **New Run**, complete or review its lead/worker models, budgets and other settings, then start it yourself. An existing roster template can supply previously chosen settings.

The model generates a plan; drafts are saved only after your confirmation. Planning never starts a Run or applies changes automatically. Providers, models and budgets for execution remain user choices. Failed Runs offer the corresponding **Plan recovery...** action.

### Preparing a project for verification

Project verification supports **MSVC x64 projects using CMake presets**. Install the project's compiler, Windows SDK, Qt kit if applicable, and other dependencies.

The target project does not need to use Qt; install a Qt kit only if that project depends on it. The verified build path is Windows with MSVC x64, CMake presets and the **Ninja** generator. The application uses your presets without rewriting them or selecting a generator for you. A resolved preset or configured build cache naming another generator, such as Visual Studio or Ninja Multi-Config, is refused with `project_setup.generator_unsupported`. If the preset does not specify a generator, CMake makes the selection; the application accepts the result only when its build cache confirms Ninja. A missing or unreadable generator entry gives `project_setup.generator_unconfirmed`. Other build systems, generators and platforms are outside this verified path.

In the project card, use **Verification setup** to select a configure/build preset pair and check it. The Backend performs a real configure and confirms the target catalog. If several pairs are available, select one explicitly. The preset's build directory must be inside the project source directory.

A successful result is stored and reused. Configuration/preset/toolchain changes or removal of the build directory invalidate it; ordinary QML/C++ source edits do not. Readiness does not replace verification of the exact proposed changes before Apply.

For a verification folder, choose a short, private, writable path in **Settings > Data and privacy > Verification folder**. On Windows the root is limited to 64 characters to leave room for external build tools. It must not overlap the project or use links/junctions.

The application prepares MSVC/SDK environment variables only for its child build processes. It neither installs an SDK nor changes your global environment. Creating a Qt Quick/Widgets project from a template remains a user/IDE step in 1.0.

### Output folders

Generated results, such as a build folder, should not be read into Runs or edited by proposals. In the project card, **Output folders** lets you declare them yourself:

1. Type a folder path relative to the project folder and choose **Preview**. The Backend checks the path and reports what it found, including whether the folder exists yet. A folder that does not exist yet can be approved; the whole project folder, links, application-protected paths and a folder that itself contains a `CMakeLists.txt` are refused.
2. If the preview finds `CMakeLists.txt` files below the folder, or the inspection was only partial (its figures are then lower bounds), tick the matching confirmation. The two confirmations are separate and neither overrides a hard refusal.
3. Choose **Approve**. The list shows each approved folder, the project folder it was approved for and whether it still applies. **Check again** inspects a folder without changing its record; **Revoke** removes the approval. If a project's folder changes, the old approval is shown as not active and can still be revoked.

The approval is your explicit decision. The application does not infer it from CMake presets, cache files or `.gitignore`, and a folder that also holds sources will hide those sources from project context. Nothing is deleted and `.gitignore` is not changed.

An approved folder is left out of the files read for new Manifest Runs, project context and follow-up planning, and proposed changes cannot write into it. A Run that has already started, its repair or continuation, a manual handoff and Apply keep using the area that was recorded when the Run started, so revoking an approval affects new work and does not rewrite earlier records. The exclusion covers the application's own supported reading and writing; it is not a sandbox against external build tools. The approvals are not yet used by every workflow (the execution-profile path does not read them), and the built-in default exclusions are separate: do not assume that other build folders are excluded without an approval.

## Data, credentials and updates

On Windows, application data normally lives at:

```text
%APPDATA%/AIOrchestrator/AIOrchestrator/
  orchestrator.sqlite
  artifacts/
  proposals/
```

The actual location is resolved through Qt's Windows profile APIs, not by overriding the `APPDATA` environment variable. API credentials are stored in **Windows Credential Manager** for the current Windows account.

Chats and Runs send selected prompts and context to the selected provider endpoint, including a same-computer server when configured. The endpoint's runtime/model determines any onward network access. Logs, proposals and artifacts may contain project content; inspect and redact them before sharing.

This version has no built-in telemetry or automatic update checker. Application-owned API requests are made through the provider adapters. This is not a network-isolation guarantee: build tools and project dependencies can make their own connections.

To update:

1. Close all application instances.
2. Back up the entire application-data folder, including the database and adjacent artifact/proposal stores.
3. Extract the new version into a **new folder**, not over the old version.
4. Start it and keep the backup until you have checked your projects and history.

Database migrations run on startup. Version **1.1.0 uses schema 79**; published 1.0.2 used schema 75, and published 1.0.0/1.0.1 used schema 70. Intermediate source builds may have a different starting schema, even when their version label still says 1.0.2. The published 1.0.2 executable refuses schema 79; to downgrade, restore its matching backup and executable.

Before upgrading an existing database, the application takes a verified SQLite online backup, including committed content still held in the write-ahead log, into a `backups` folder next to the database. A schema-75 database receives a name like `orchestrator.sqlite.pre-migration-v75-to-v79.<UTC time>.sqlite`. If the backup cannot be made, the migration does not run. Backups are never deleted or rotated automatically, and a crash during a copy can leave an unfinished `.attempt` folder behind; remove such files yourself only when you are sure you no longer need them. A backup is a copy to restore deliberately, not an automatic rollback. Keep making your own backup of the whole application-data folder before updating.

### Reading costs and unfinished compactions

The Overview **Project cost estimate** combines recorded model executions and stored memory-compaction costs. It keeps their breakdown visible. Missing prices remain incomplete or unknown; an unavailable read clears the displayed result rather than presenting an old total as current. Chat totals use recorded attempts, including earlier attempts retained after clearing session counters. Comparison and compaction history also retain the price-completeness state.

These are recorded estimates, not your provider's invoice. Stored compaction amounts are not recalculated using today's catalog. The Sol seed update preserves custom prices and does not rewrite historical amounts. Reading the monetary records and coverage is best-effort; it is not one atomic database snapshot.

Unfinished compaction protocols are shown separately from money. A stored open or unresolved intent does not prove that a provider received a request, that it is still running, or what it charged. Startup recovery for the owning file database inspects these records without sending another provider request or inventing a cost entry. A write with an unknown outcome remains explicitly unconfirmed. See the [1.1.0 guide](docs/releases/1.1.0.md) for the current update checklist and the historical [1.0.2 guide](docs/releases/1.0.2.md) for the limits of compaction recovery.

## Architecture

```text
Qt Quick / QML desktop
  -> Qt controllers and read models (BackendBridge)
  -> Qt-free application services and workflow runners
  -> provider adapters, audited workspace tools, SQLite and file stores
```

The Backend owns scope, task dependencies, budgets, proposal validation and Apply decisions. QML presents state and sends commands; it does not own provider credentials or database access. Model output is untrusted input, not authority to bypass workspace or review policies.

The normal change workflow is planning -> bounded worker execution -> proposals -> combined candidate verification -> human review -> Apply. Runs and attempts retain their diagnostic history; a failed attempt is not overwritten by a later Retry.

### Repository layout

```text
First_AI_Agents/              Qt-free Backend, provider adapters, persistence and tests
UI_AI_Orchestrator/           Qt adapter, QML desktop, assets and UI tests
cmake/                       Shared version and test/build helpers
packaging/                   Portable ZIP, dependency notices and source bundles
.github/workflows/           Windows Debug/Release CI
out/                         Local generated builds/artifacts (ignored by Git)
```

The role files under `First_AI_Agents/First_AI_Agents/prompts/` are functional project inputs, not disposable development notes.

## Build from source

### Prerequisites

- Windows x64 and Visual Studio C++ build tools with MSVC and Windows SDK.
- Qt 6 with the MSVC x64 kit and Qt Quick/Quick Controls modules.
- CMake, Ninja, Git and vcpkg.

Packaging currently targets Qt **6.11.1**. The Windows CI workflow uses Qt **6.10.3** and its hosted MSVC toolchain. Exact compiler, CMake and runtime versions must be recorded in the distributed package's **BUILD-INFO**; a source version bump is not a new binary-build result. The dependency baseline is pinned in [First_AI_Agents/vcpkg.json](First_AI_Agents/vcpkg.json). SQLite **3.44.0 or newer** is required; the release dependencies use 3.53.1.

Run the commands below in a **Visual Studio x64 developer terminal**. Automatic environment preparation inside the application is for project-verification child processes, not this source-build shell.

```powershell
git clone https://github.com/justVladislav/AI_Orchestrator.git
cd AI_Orchestrator

# Set these to your installed tools; override the machine-specific preset defaults.
$qtPrefix = 'C:/Qt/6.11.1/msvc2022_64'
$vcpkgRoot = 'C:/c++_libs_tools/vcpkg'

cmake --preset x64-release "-DCMAKE_PREFIX_PATH=$qtPrefix" "-DCMAKE_TOOLCHAIN_FILE=$vcpkgRoot/scripts/buildsystems/vcpkg.cmake"
cmake --build --preset x64-release --parallel 4
ctest --test-dir out/build/x64-release --output-on-failure
```

The built desktop executable is `out/build/x64-release/UI_AI_Orchestrator/appUI_AI_Orchestrator.exe`. Keep its deployed runtime files beside it; copying only the EXE is not a portable distribution. For a deeply nested checkout, override the preset's binary directory with a short `-B` path and use that same directory with `cmake --build` and `ctest --test-dir`; MSVC can still reject overlong object paths even when Windows long paths are enabled.

For Debug, substitute `x64-debug`; `ctest --preset x64-debug` is also provided. See the [Backend README](First_AI_Agents/First_AI_Agents/README.md) and [desktop README](UI_AI_Orchestrator/README.md) for subsystem work and standalone configurations. Other platform presets exist, but Windows x64 is the distributed and release-validated 1.0 target.

## Tests

Ordinary tests do not call paid providers or require a running Ollama server. They use deterministic fakes, temporary databases, and some local loopback HTTP servers; the Windows compaction crash suite uses controlled child processes. The suite covers workflow/planner validation, workspace boundaries, proposal review/Apply, persistence, readiness, provider contracts, accounting, startup recovery, and real-QML loading.

Release test executables retain their `assert()` checks; a dedicated canary detects disabled assertions. The [Windows CI workflow](.github/workflows/windows-ci.yml) builds and tests Debug and Release. Check [Actions](https://github.com/justVladislav/AI_Orchestrator/actions) for the result of the specific commit you use.

Optional real-toolchain tests can be enabled with `AIO_TEST_QT_PREFIX` (MSVC Qt kit) and `AIO_TEST_QT_MINGW_PREFIX` (unsupported-kit refusal). They invoke local tools, not provider APIs.

For QML changes, also inspect the `all_qmllint` output and run the real-QML tests. Fix a reproduced defect with a regression test; do not relax scope or verification guards to obtain a green result.

## Release packaging

Use a clean tracked checkout and a completed Release build. The product version comes from [cmake/AIOrchestratorVersion.cmake](cmake/AIOrchestratorVersion.cmake); a stable release has an empty prerelease suffix.

Packaging currently targets Qt 6.11.1 and the pinned curl/SQLite/zlib dependencies. It needs their matching local sources, the Qt SPDX inventories and the compiler's redistributable CRT. If Qt's source `.tag` is a tree hash rather than a commit, supply a Git checkout of the matching upstream commit through `-QtDeclarativeSourceRoot`.

1. Run `packaging/New-SourceBundle.ps1` with `-SourceRoot`, `-BuildDir`, `-OutDir` and `-Version`.
2. Run `packaging/New-PortableZip.ps1` with the same source/build paths, an output directory, and `-SourceBundleDir` pointing to the first output.
3. Publish the binary ZIP/hash **and all three companion source archives/hashes** together. `SOURCE-INFO.txt` identifies the corresponding source.
4. Retain the build provenance and verification report with the release.

Run scripts with process-only `-ExecutionPolicy Bypass` if your shell policy requires it; do not change the machine-wide policy.

The package includes application/dependency licence texts, Qt attribution/SPDX information and build metadata. Packaging checks imports, app-local CRT, forbidden data/debug file types, matching source hashes and every file after ZIP extraction.

The manifest/parser checks are in [Test-ReleasePackaging.ps1](packaging/verify/Test-ReleasePackaging.ps1). The [portable guide](packaging/README-portable.txt) and [clean-machine checklist](packaging/verify/CLEAN-MACHINE-CHECKLIST.md) describe launch and verification. The clean-profile script refuses an existing profile database; do not bypass it on an account holding real data.

## Known limits

- Comparison is experimental and partially implemented. Response synthesis and per-result retry are unavailable in 1.0. Automated scores use deterministic text heuristics and should not be interpreted as proof of answer correctness or model quality.
- Local/OpenAI-compatible execution implements Chat Completions against same-computer servers. Maintainer live checks covered one gemma4:26b configuration and Create proposals with one or two tasks at Parallelism 1. The successful two-task run used Max output 16384 and Retry; per-proposal diff review and intermediate workspace auditing were not fully recorded. Backend verification for that canary checked file existence; output bytes were independently checked afterwards. Modify/Delete, more tasks, higher parallelism, other models/servers, repeatability and build/lint/test verification of local-model output are not live-certified. See the [validation boundary](docs/releases/1.1.0.md#validation-boundary).
- Project verification supports MSVC x64/CMake presets, not MinGW or ARM. Qt project-template generation and a full verification-profile editor are not included.
- The portable executable is unsigned; there is no installer.
- Large single-worker tasks can exceed a provider's output/turn limits. A failed model attempt is not proof that a proposed feature was delivered.
- Verification uses the configured build/lint/test actions; it is not an automatic interactive GUI acceptance test.
- Startup/database-loading and provider-switch responsiveness have further optimisation work.
- Unicode and long-path fixes cover reproduced scenarios; not every legacy path conversion has been audited or changed.
- Some multi-worker/provider recovery scenarios have automated coverage but are not independently live-accepted in every configuration.
- A previously observed intermittent memory-history layout test failure remains under investigation. Successful runs have not established its cause or proved that it is fixed.
- Compaction recovery covers process interruption; it does not guarantee recovery of provider billing details, delivery certainty, or durability under power loss. It does not automatically continue a truncated model response.

## Reporting issues and contributing

For suspected security vulnerabilities, follow [SECURITY.md](SECURITY.md) instead of posting details publicly.

Open an [issue](https://github.com/justVladislav/AI_Orchestrator/issues) with the application version, Windows/toolchain details, reproduction steps, expected behaviour and exact error code. For a Run failure, include its ID and relevant **redacted** diagnostics. Never post API credentials, a private database or an unreviewed project archive.

Keep QML presentation separate from Backend policy. Add focused regression coverage for behaviour changes, document any compatibility/migration impact, and keep generated reports, credentials and local build artifacts out of Git.

## Licence

Copyright (C) 2026 **justVladislav**. Original project material is licensed under **GPL-3.0-only**; see [LICENSE](LICENSE) and [COPYRIGHT](COPYRIGHT).

Third-party code and bundled libraries keep their own copyrights and terms; see [THIRD-PARTY-NOTICES.txt](THIRD-PARTY-NOTICES.txt) and the package's `LICENCES/` folder. The application's licence does not relicense Qt, Microsoft runtime components or other dependencies.

Distribute the application and dependency source archives alongside binary downloads with the same access permissions. GitHub's automatic application-source archive alone does not include the dependency sources.

The software is provided without warranty to the extent permitted by applicable law; the full licence governs.
