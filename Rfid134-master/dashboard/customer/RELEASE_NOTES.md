# Customer dashboard release notes

## 6.3.1 — Chart selection layout (delivery v6.1)

Target: unchanged delivered firmware **1.5 / `main_2Ant` /
`dbf098dbd869d88fe63274aad421fdba6d7ed18a`**, PCB v2/v3. No firmware update needed.

- Chart antenna and tag checkboxes are listed one per line, aligned to the left.
- **All** and **None** sit side by side at the top of the tag list.

Everything else is as in 6.3.0 below.

## 6.3.0 — Chart antenna and tag selection (built for review, not delivered)

Target: unchanged delivered firmware **1.5 / `main_2Ant` /
`dbf098dbd869d88fe63274aad421fdba6d7ed18a`**, PCB v2/v3. No firmware update needed.

- Add **Antennas to display in the chart** (ANT1/ANT2) checkboxes and a **Tags to display
  in the chart** checkbox list with **All** / **None**. Choices
  persist across reruns and Live View updates; new tags start checked; tags with no
  temperature are labelled. The table and CSV keep all records. The temperature axis
  fits the visible antennas and tags.
- User Guide: correct the version (was shown as 6.2.0), cover Mac and Linux apps and
  Linux serial ports, note that a retried read can take up to about a minute, and
  remove developer-only log names from Troubleshooting.
- Header caption reads the version from `customer_protocol.VERSION`.

Serial/read/configuration behavior is unchanged from 6.2.1. Packages are not built yet;
the frozen 6.2.1 release under `releases/rfid-reader-2026/` is unchanged.

## 6.2.1 — Final deliverable for RFID Reader 2026

Target: delivered firmware **1.5 / `main_2Ant` /
`dbf098dbd869d88fe63274aad421fdba6d7ed18a`**, PCB v2/v3.

- Establish one editable dashboard using its original long filename under `src/`.
- Put launch/build/dependency tools under `packaging/` and keep regression tests under `tests/`.
- Pin the delivered firmware version, branch and full commit in source comments and manifests.
- Rebuild all four native packages from this source layout and version.
- Test macOS launch via Finder/LaunchServices, extending the previous direct-executable checks.
- Store one package per platform in an immutable release, with source snapshot, hashes and evidence.
- Track executable packages through Git LFS; ignore generated working products and caches.

The dashboard's serial/read/configuration behavior is unchanged from customer 6.2.0.
The firmware baseline is unchanged. Customer-machine launch/physical reader acceptance
remains explicit in the release manifest.

## 6.2.0 — Initial customer packaging

Derived from the preferred local dashboard for delivered firmware dbf098d. Removed
unsupported single-antenna controls; retained dual Read Now, Live View and configuration
protections. Added Windows x64, macOS ARM/Intel and Linux x64 packaging. A local macOS
Finder registration failure was resolved by installing a clean Apple Silicon copy in the
user Applications folder; its precise initial registration-state cause was not established.
