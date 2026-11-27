# Release signing (SignPath Foundation)

Windows Smart App Control and App Control (WDAC) block unsigned DLLs (issue #7, error 0xC0E90002 / Win32 4551).
Tagged releases are signed through SignPath once the setup below is done. Until then CI builds unsigned, as before.

## 1. Apply

Apply at https://signpath.org/apply. Requirements include an OSI license (MIT), MFA on GitHub and SignPath for every
team member, and the "Code signing policy" section in README.md. SignPath decides whether to accept the project.

## 2. Configure SignPath

In the SignPath project, create two artifact configurations with these slugs. GitHub artifacts arrive as zip files.

`runtime`:

```xml
<artifact-configuration xmlns="http://signpath.io/artifact-configuration/v1">
  <zip-file>
    <pe-file path="HuntReplay.Media.dll">
      <authenticode-sign />
    </pe-file>
  </zip-file>
</artifact-configuration>
```

`exe`:

```xml
<artifact-configuration xmlns="http://signpath.io/artifact-configuration/v1">
  <zip-file>
    <pe-file path="HuntReplayStudio.exe">
      <authenticode-sign />
    </pe-file>
  </zip-file>
</artifact-configuration>
```

SignPath also requires product name and version metadata to be set on the signed files; check its validation
messages on the first signing request.

## 3. Configure GitHub

In the repository settings (Secrets and variables > Actions):

- Secret `SIGNPATH_API_TOKEN`
- Variables `SIGNPATH_ORGANIZATION_ID`, `SIGNPATH_PROJECT_SLUG`, `SIGNPATH_SIGNING_POLICY_SLUG`

Push a `v*` tag. The `windows-build` job then runs `Build.ps1 -RuntimeOnly`, signs `HuntReplay.Media.dll`,
runs `Build.ps1 -UseExistingRuntime` (the hash manifest is written after signing), signs the exe and publishes it.

## Known gap

SignPath signs only binaries built from this repository, so the FFmpeg DLLs stay unsigned and Smart App Control can
still block them. Closing that needs FFmpeg linked statically into HuntReplay.Media.dll.
