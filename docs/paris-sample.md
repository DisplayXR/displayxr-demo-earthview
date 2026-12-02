# The keyless Paris sample

With no Google Map Tiles API key, EarthView opens on a small built-in 3D
sample of Paris: a 2.4 km square around the Eiffel Tower (Champ de Mars,
Trocadéro, the Seine). It loads through the same cesium-native 3D Tiles path
as Google's tiles, from a local `tileset.json` + glb tiles, so the renderer
does not change. Google tiles may not be bundled or cached offline under the
Map Tiles API policies, so the sample comes from a different, open source.

## Source and licence

| | |
|---|---|
| Surface model | **MNS LiDAR HD** (IGN), 1 m sampling, raw heights from the Géoplateforme WMS-R layer `IGNF_LIDAR-HD_MNS_ELEVATION.ELEVATIONGRIDCOVERAGE.WGS84G` |
| Imagery | **BD ORTHO®** aerial photographs (IGN), about 0.3 m per pixel, WMS-R layer `ORTHOIMAGERY.ORTHOPHOTOS` (daytime survey imagery) |
| Licence | [Licence Ouverte / Open Licence 2.0](https://www.etalab.gouv.fr/licence-ouverte-open-licence) (Etalab), as listed for both datasets on data.gouv.fr |
| On-screen attribution | `Sample data: IGN BD ORTHO & LiDAR HD, Licence Ouverte 2.0` (short form `Data © IGN, Licence Ouverte 2.0` where space is tight) |

The Licence Ouverte 2.0 allows copying, redistribution, adaptation and
commercial use, free of charge, on condition that the source is credited (with
the date of last update where possible). The zip carries an `ATTRIBUTION.txt`
with the full credit, and every glb carries it in `asset.copyright`. The app
shows the attribution whenever the sample is on screen, and hides the Google
logo then (that logo belongs to Google data only).

Only daytime aerial imagery is used.

## How it is built

`scripts/paris_sample/make_paris_sample.py` (Python 3 + numpy + Pillow,
optional `gltf-pipeline` for Draco) downloads the two layers, triangulates the
surface model as a height field draped with the orthophoto, and cuts it into a
4-level quadtree (85 glb tiles, 128×128 cells each, skirts against LOD cracks,
REPLACE refinement). Being a 2.5D surface model, walls are vertical drapes and
the tower is a solid silhouette, not its lattice; it is a sample, not a
replacement for the photogrammetry.

The tile transforms are written in the glTF Y-up frame because EarthView's
renderer applies the Y-up→Z-up rotation on the left of the tile transform
(`yUpToZUp() * Tile::getTransform()`, as the M0 spike does). A generic 3D Tiles
viewer would misplace these tiles; that is fine, they are only for this app.

## Offline by construction

The sample needs no network at all. Its tileset is opened with a file-only
accessor: in a sample session no network accessor exists, so a stray non-file
URL fails at once instead of waiting on a socket, and
`TileEngine::networkRequestCount()` stays at zero. With no key the first frame
never waits on Google, DNS or a proxy.

A launch **with** a key (an environment variable, or one saved earlier with
the in-app dialog) streams Google as before. If Google's `root.json` cannot be
fetched (no network, a firewall, a key Google rejects) or does not arrive
within the root timeout, `TileEngine::update()` opens the sample instead of
leaving an empty sky, and the app follows it (`usingSample()` is re-read every
frame). The log says why, for example
`Google root.json could not be fetched (no network?) — showing the bundled Paris sample`.

`tests/sample_offline_test.cpp` (`earthview_sample_offline_test`, also a
`ctest` test) checks both headlessly, with no GPU, window, runtime or key:
the keyless sample reaches render content with zero network requests, and a
keyed launch against a refused or silent `root.json` falls back to it. CI runs
it with outbound networking removed: a fresh network namespace on Linux,
`sandbox-exec` on macOS, and a Windows Firewall outbound block on the test exe.

## How it ships

The data is not in git. The zip is attached to the `sample-data-paris-1`
release of this repo and pinned in [`paris_sample.lock`](../paris_sample.lock)
(URL + SHA-256), which both `cmake/ParisSample.cmake` (desktop) and
`android/build.gradle` read. The build downloads it, checks the hash, and
places `paris_sample/` next to the executable; the installers package it from
there (Windows `$INSTDIR\paris_sample`, macOS `Contents/Resources/paris_sample`,
Linux `/usr/lib/displayxr-demos/earthview/paris_sample`, Android
`assets/paris_sample`, unpacked to app storage on first launch).

Size: about 28 MB (zip and unpacked are about the same; the tiles are already
JPEG + Draco).

Options: `-DEARTHVIEW_BUNDLE_SAMPLE=OFF` builds without it (keyless launches
then ask for a key as before); `-DEARTHVIEW_PARIS_SAMPLE_ZIP=<path>` (Android:
`-PparisSampleZip=`) uses a local copy; `EARTHVIEW_SAMPLE_DIR=<dir>` points the
app at another tileset directory; `EARTHVIEW_SAMPLE=1` opens the sample even
with a key.

To publish new data: run the script, zip `paris_sample/` (`zip -X -r`), attach
it to a new `sample-data-paris-N` release, and update both lines of
`paris_sample.lock`.
