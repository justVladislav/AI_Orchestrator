# Clean-machine check of the portable package

This is the procedure for **1.1.0 / schema 79**, not a record that the checks have passed. Record fresh-profile and upgrade results separately for the exact distributed package.

The release check needs a Windows that has **no Qt, no Visual Studio and no AI Orchestrator data** - Windows Sandbox, a fresh VM or
another PC. A separate Windows user on the build machine isolates the database but **not** the installed libraries, so it is not enough.

Everything below is done **inside** that clean environment. The package is `AIOrchestrator-<version>-win-x64.zip`; compare its SHA-256
with `AIOrchestrator-<version>-win-x64.zip.sha256` before you start.

## 0. Prepare (about 2 minutes)

1. Copy the ZIP, the `.sha256` file and (for the upgrade check, optional) a **copy** of an older database into the environment.
2. `Get-FileHash <zip> -Algorithm SHA256` must equal the value in the `.sha256` file.
3. Unzip the whole ZIP into a folder, for example `C:\AIO`.
4. Windows PowerShell, in the unzipped folder: `Set-ExecutionPolicy -Scope Process Bypass`.
   The script `packaging\verify\Test-PortablePackage.ps1` is **not** inside the ZIP; copy it from the repository next to the unzipped folder.

## 1. Automatic part (first start, database, second start)

```powershell
.\Test-PortablePackage.ps1 -PackageDir C:\AIO\AIOrchestrator-1.1.0-win-x64 -ExpectedSchema 79 -ProjectName 'RC check project' -Interactive
```

It starts the real application twice and writes `package-check-report.txt`. It refuses to run if the profile already has a database.

## 2. Create a project through the interface (while the script waits at "press Enter")

| # | Where | What to do | Expected |
|---|---|---|---|
| 1 | Window title bar / taskbar | Look at the application | The window is titled **AI Orchestrator**, the icon is the application icon (not a blank one) |
| 2 | Left navigation > **Projects** > button **New project** | In the *New project* dialog fill **Name** = exactly **`RC check project`**, the project folder field with an existing folder (for example `C:/AIO-work`, create it first), and **Description** with any text; press **Create project**. If the dialog asks for anything else, write down what | The project appears in the list; no error message |
| 3 | Left navigation > **Settings** > Diagnostics | Read *Application version* and *Database status* | Version reads **1.1.0**; *Database status* does not say "unavailable" |
| 4 | Left navigation > **Settings** > **Data and privacy** > **Verification folder** | Look at the field and the line under it | The field is empty, its grey placeholder shows a folder under the user's Temp, the line says **In use: ...** and the **Use default** button is dimmed |
| 5 | Same row | Type `relative\folder` and press **Apply** | A red line says the folder must be an absolute path; **Use default** stays dimmed (nothing was stored) |
| 6 | Same row | Type `C:\AIO-vf` (a folder that does not exist yet) and press **Apply** (or Enter) | The line says **In use: C:\AIO-vf**; the folder now exists in Explorer; **Use default** is enabled |
| 7 | Same row | Type a path of more than 64 characters (for example `C:\` plus 70 letters) and press **Apply** | A red line says the path is too long (at most 64 characters) and what to do; the folder from step 6 stays in force |
| 8a | Left navigation > **Projects** > **New project** (**mandatory, Unicode**) | In Explorer create the folder `C:\AIO-work\папка-測試` (Cyrillic and Chinese letters; copy the name from here). Create a project named `RC unicode project` with that folder | The project appears in the list with its folder path shown unchanged; **the application stays open** (before the fix of `73661b3` a folder name the Windows ANSI code page cannot hold ended the application) |
| 8 | Left navigation > **Providers and models** | Open the page (do **not** enter a real key unless you want to) | The page opens; adding a provider of kind OpenAI/Anthropic offers the built-in model catalog |

Then press Enter in the PowerShell window: the script closes the application, checks that the project name is in the database file,
starts the application again and asks:

| # | Where | Expected |
|---|---|---|
| 9 | Projects page after the restart | **`RC check project`** is listed (answer `y` in PowerShell) |
| 9a | Projects page after the restart (**mandatory, Unicode**) | **`RC unicode project`** is listed with the same folder path |
| 10 | Settings > Data and privacy > Verification folder after the restart | The field still holds `C:\AIO-vf` and the line says **In use: C:\AIO-vf** (the setting is stored in the database) |

## 3. Upgrade from the published 1.0.2 (separate clean profile)

For release upgrade acceptance, use another clean profile with a consistent, closed copy of a database created by the **published 1.0.2 executable (schema 75)**. Keep the fixture original unchanged; do not omit committed WAL content from a live database copy. A source build labelled 1.0.2 may already use schema 79 and is not sufficient provenance. Run the script **instead of** step 1 in that separate profile:

```powershell
.\Test-PortablePackage.ps1 -PackageDir C:\AIO\AIOrchestrator-1.1.0-win-x64 -ExistingDb C:\AIO\old-copy.sqlite -ExpectedSchema 79
```

Expected: `schema version 79` after the first normal close, the matching verified pre-migration backup remains schema 75, and the application opens again. The script checks startup/schema/restart; these results alone do not prove preservation of all data.

Use controlled fixture data, or an explicitly approved copy of older data, in the isolated environment. Record known project/chat/model IDs and valid positive price fields before upgrading; compare those selected records afterwards without publishing personal content. Check that zero unspecified prices are unknown, positive rates remain entered, local agent tools need explicit admission, and local request limits have no added default. The four schema steps should preserve the existing control records; new schema objects or expected catalog entries are not data loss.

Keep the original fixture and its checksum, identify the published executable used to create it, and record the before/after checks and backup alongside the package report. A fixture, a schema number or old migration results do not imply this release's upgrade acceptance. Never run this script in the owner's live profile or use APPDATA overrides as profile isolation.

## 3a. Local-provider form checks (no model server required)

In the clean package, add a Local runtime provider with a loopback address and a disposable model ID such as `package-ui-check`. Do not press Check connection or send generation requests for this offline form check.

- Enter Context 32768 and Max output 16384 in Add model, save, then reopen Edit model. Max output must remain 16384. These test values do not describe an installed model.
- With zero unspecified rates the row says **Price not set**; this is not Free. The Edit form exposes agent-tool admission, initially not allowed. The Add form explains that admission is configured afterwards.
- Check that context/output/server-start guidance is readable, Save/Cancel remain reachable, and no Run or request is created by editing metadata.

## 3b. Optional project-verification check (separate toolchain-equipped environment)

This section needs Visual Studio C++ tools and, for Qt projects, a Qt MSVC kit. Keep it separate from the clean-machine runtime-library check. Real Manifest Runs can make billable requests and are outside the offline package check; perform them only with explicit intent.

Start the application **from the Start menu or the portable folder - not** from a developer prompt (the point is that it must work without one).

| # | Where | What to do | Expected |
|---|---|---|---|
| 11 | Projects > select a project | Look at the **Verification setup** block | An unverified project says **Not checked yet**; an already checked project shows its saved status. Looking alone starts no setup |
| 12 | Projects > **New project** > *Verification setup* | With **existing presets**, press **Test configuration**. With **create local preset**, first create the project, then use **Check again** in its card (there is no Test configuration button in create mode) | A real configure runs (it can take a minute). **Ready / Configured; N targets confirmed**, or a red line with the reason (for example the Windows SDK is missing) - never "confirmed" without a configure |
| 13 | Create the project, select it, press **Check again** in **Verification setup** | Wait | **Ready — configured, N build targets confirmed**, with the preset pair shown; closing and reopening the application shows the same |
| 14 | Start a **Manifest** Run on that project (the Mock workflow does not use the setup) | Look at Run Details | The Run is not stopped for the setup and no second configure is started (the build folder's `CMakeCache.txt` keeps its modification time) |
| 15 | Add a line to the project's root `CMakeLists.txt`, open Projects, press **Check again** | | It configures again and is Ready again; **editing only a `.qml` file does not make it ask again** |
| 16 | Rename the preset's build folder or delete it (`build\local-qt-debug`), start a Manifest Run | | The Run first repairs the build folder (no provider cost) and then plans; if it cannot, the Run fails at once with the reason, **before any provider call** |

## 4. What to send back

`package-check-report.txt` (every line starts with PASS / FAIL / INFO), and for any FAIL a screenshot of the window or the text of the error.
Record in the report header which environment it was (Sandbox / VM / PC, Windows build) - the script prints the Windows build itself.
