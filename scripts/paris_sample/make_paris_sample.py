#!/usr/bin/env python3
# Copyright 2026, The DisplayXR Project and its contributors
# SPDX-License-Identifier: Apache-2.0
"""Build EarthView's keyless Paris sample: a small local 3D Tiles tileset.

Source data (both IGN open data, Licence Ouverte / Open Licence 2.0 "Etalab",
which allows redistribution and commercial reuse with attribution):

  * Surface model : MNS LiDAR HD (IGN), via the Geoplateforme WMS-R layer
                    IGNF_LIDAR-HD_MNS_ELEVATION.ELEVATIONGRIDCOVERAGE.WGS84G
                    (raw float32 heights, NGF-IGN69 altitudes)
  * Imagery       : BD ORTHO(R) aerial photographs (IGN), via the WMS-R layer
                    ORTHOIMAGERY.ORTHOPHOTOS (daytime aerial survey)

The surface model is triangulated as a height field and draped with the
orthophoto, then cut into a 4-level quadtree of glb tiles (REPLACE
refinement, skirts against LOD cracks). The output loads through the same
cesium-native 3D Tiles path as Google Photorealistic 3D Tiles, so the
renderer does not change.

This is a ONE-TIME build step for maintainers: the result is zipped and
attached to a GitHub release of this repo, and every build fetches that zip
from a pinned URL with a SHA-256 check (cmake/ParisSample.cmake). Re-running
it later may give different bytes if IGN updates its imagery.

    python3 -m venv /tmp/v && /tmp/v/bin/pip install numpy pillow
    npm i gltf-pipeline@4.3.0          # optional: Draco mesh compression
    /tmp/v/bin/python scripts/paris_sample/make_paris_sample.py \
        --out /tmp/paris --cache /tmp/paris-cache \
        --gltf-pipeline node_modules/.bin/gltf-pipeline
"""

import argparse
import io
import json
import math
import os
import struct
import subprocess
import sys
import time
import urllib.request

import numpy as np
from PIL import Image

# ── Area ────────────────────────────────────────────────────────────────
CENTER_LAT = 48.85826  # Eiffel Tower
CENTER_LON = 2.29450
HALF_SIZE_M = 1200.0  # 2.4 km x 2.4 km square
LEVELS = 4  # 0..3 → 8x8 leaf tiles of 300 m
GRID = 128  # cells per tile side at every level
LEAF_TEX = 1024  # leaf texture size (~0.29 m/px)
TEX = {0: 1024, 1: 1024, 2: 1024, 3: LEAF_TEX}
DSM_PX = 2400  # 1 m surface-model sampling over 2.4 km
JPEG_QUALITY = 80
# NGF-IGN69 altitude -> WGS84 ellipsoid height near the Champ de Mars
# (RAF20 geoid undulation, constant to well under a metre over 2.4 km).
GEOID_N = 44.6

WMS = "https://data.geopf.fr/wms-r/wms"
DSM_LAYER = "IGNF_LIDAR-HD_MNS_ELEVATION.ELEVATIONGRIDCOVERAGE.WGS84G"
ORTHO_LAYER = "ORTHOIMAGERY.ORTHOPHOTOS"

COPYRIGHT = "IGN - BD ORTHO, MNS LiDAR HD (Licence Ouverte 2.0)"

A = 6378137.0
F = 1.0 / 298.257223563
E2 = F * (2.0 - F)


def bbox_deg():
    phi = math.radians(CENTER_LAT)
    s = math.sin(phi)
    n = A / math.sqrt(1.0 - E2 * s * s)
    m = A * (1.0 - E2) / (1.0 - E2 * s * s) ** 1.5
    dlat = math.degrees(HALF_SIZE_M / m)
    dlon = math.degrees(HALF_SIZE_M / (n * math.cos(phi)))
    return (CENTER_LAT - dlat, CENTER_LON - dlon, CENTER_LAT + dlat, CENTER_LON + dlon)


def ecef(lat_deg, lon_deg, h):
    phi = np.radians(lat_deg)
    lam = np.radians(lon_deg)
    s = np.sin(phi)
    n = A / np.sqrt(1.0 - E2 * s * s)
    x = (n + h) * np.cos(phi) * np.cos(lam)
    y = (n + h) * np.cos(phi) * np.sin(lam)
    z = (n * (1.0 - E2) + h) * s
    return np.stack([x, y, z], axis=-1)


def fetch(url, path):
    if os.path.exists(path):
        return open(path, "rb").read()
    for attempt in range(5):
        try:
            req = urllib.request.Request(url, headers={"User-Agent": "earthview-sample-builder"})
            with urllib.request.urlopen(req, timeout=120) as r:
                data = r.read()
                ctype = r.headers.get("Content-Type", "")
            if "xml" in ctype or "html" in ctype:
                raise RuntimeError("WMS error: " + data[:300].decode("utf-8", "replace"))
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "wb") as f:
                f.write(data)
            time.sleep(0.1)  # stay well under the Geoplateforme rate limit
            return data
        except Exception as e:  # noqa: BLE001
            print(f"  retry {attempt + 1}: {e}", file=sys.stderr)
            time.sleep(2 + attempt * 3)
    raise SystemExit("download failed: " + url)


def getmap(layer, bbox, w, h, fmt):
    s, w_, n, e = bbox
    # WMS 1.3.0 + EPSG:4326 = lat,lon axis order.
    return (f"{WMS}?SERVICE=WMS&VERSION=1.3.0&REQUEST=GetMap&LAYERS={layer}&STYLES="
            f"&CRS=EPSG:4326&BBOX={s:.8f},{w_:.8f},{n:.8f},{e:.8f}"
            f"&WIDTH={w}&HEIGHT={h}&FORMAT={fmt}")


def load_sources(cache):
    bb = bbox_deg()
    print("bbox (S,W,N,E):", bb)
    dsm_raw = fetch(getmap(DSM_LAYER, bb, DSM_PX, DSM_PX, "image/x-bil;bits=32"),
                    os.path.join(cache, "dsm.bil"))
    dsm = np.frombuffer(dsm_raw, "<f4").reshape(DSM_PX, DSM_PX).astype(np.float64)
    if (dsm < -100).any():
        # No-data cells (none expected here): fill with the median ground.
        dsm[dsm < -100] = np.median(dsm[dsm > -100])
    n = 1 << (LEVELS - 1)
    s, w, nn, e = bb
    dlat = (nn - s) / n
    dlon = (e - w) / n
    mosaic = np.zeros((n * LEAF_TEX, n * LEAF_TEX, 3), np.uint8)
    for r in range(n):  # r = 0 is the northern row
        for c in range(n):
            tb = (nn - (r + 1) * dlat, w + c * dlon, nn - r * dlat, w + (c + 1) * dlon)
            data = fetch(getmap(ORTHO_LAYER, tb, LEAF_TEX, LEAF_TEX, "image/jpeg"),
                         os.path.join(cache, f"ortho_{r}_{c}.jpg"))
            img = Image.open(io.BytesIO(data)).convert("RGB")
            mosaic[r * LEAF_TEX:(r + 1) * LEAF_TEX, c * LEAF_TEX:(c + 1) * LEAF_TEX] = np.asarray(img)
        print(f"  ortho row {r + 1}/{n}")
    return bb, dsm, mosaic


def bilinear(img, fy, fx):
    """Sample img at fractional pixel-centre coords (arrays)."""
    h, w = img.shape
    fy = np.clip(fy, 0, h - 1)
    fx = np.clip(fx, 0, w - 1)
    y0 = np.floor(fy).astype(int)
    x0 = np.floor(fx).astype(int)
    y1 = np.minimum(y0 + 1, h - 1)
    x1 = np.minimum(x0 + 1, w - 1)
    ty = fy - y0
    tx = fx - x0
    return ((img[y0, x0] * (1 - tx) + img[y0, x1] * tx) * (1 - ty) +
            (img[y1, x0] * (1 - tx) + img[y1, x1] * tx) * ty)


def pad4(b, fill=b"\x00"):
    return b + fill * ((4 - len(b) % 4) % 4)


def write_glb(path, pos, uv, idx, jpeg):
    bin_parts = []
    views = []
    off = 0
    for data, target in ((pos.astype("<f4").tobytes(), 34962), (uv.astype("<f4").tobytes(), 34962),
                         (idx.astype("<u2").tobytes(), 34963), (jpeg, None)):
        v = {"buffer": 0, "byteOffset": off, "byteLength": len(data)}
        if target:
            v["target"] = target
        views.append(v)
        data = pad4(data)
        bin_parts.append(data)
        off += len(data)
    binchunk = b"".join(bin_parts)
    gltf = {
        "asset": {"version": "2.0", "generator": "earthview make_paris_sample.py",
                  "copyright": COPYRIGHT},
        "extensionsUsed": ["KHR_materials_unlit"],
        "scene": 0,
        "scenes": [{"nodes": [0]}],
        "nodes": [{"mesh": 0}],
        "meshes": [{"primitives": [{"attributes": {"POSITION": 0, "TEXCOORD_0": 1},
                                    "indices": 2, "material": 0}]}],
        "materials": [{"pbrMetallicRoughness": {"baseColorTexture": {"index": 0},
                                                "metallicFactor": 0.0, "roughnessFactor": 1.0},
                       "extensions": {"KHR_materials_unlit": {}}}],
        "textures": [{"source": 0, "sampler": 0}],
        "samplers": [{"magFilter": 9729, "minFilter": 9987, "wrapS": 33071, "wrapT": 33071}],
        "images": [{"bufferView": 3, "mimeType": "image/jpeg"}],
        "buffers": [{"byteLength": len(binchunk)}],
        "bufferViews": views,
        "accessors": [
            {"bufferView": 0, "componentType": 5126, "count": len(pos), "type": "VEC3",
             "min": pos.min(axis=0).tolist(), "max": pos.max(axis=0).tolist()},
            {"bufferView": 1, "componentType": 5126, "count": len(uv), "type": "VEC2"},
            {"bufferView": 2, "componentType": 5123, "count": len(idx), "type": "SCALAR"},
        ],
    }
    js = pad4(json.dumps(gltf, separators=(",", ":")).encode(), b" ")
    total = 12 + 8 + len(js) + 8 + len(binchunk)
    with open(path, "wb") as f:
        f.write(struct.pack("<III", 0x46546C67, 2, total))
        f.write(struct.pack("<II", len(js), 0x4E4F534A) + js)
        f.write(struct.pack("<II", len(binchunk), 0x004E4942) + binchunk)


def build_tile(level, r, c, bb, dsm, mosaic):
    """Return (pos_yup_local, uv, idx, jpeg, center_ecef, region, spacing)."""
    s, w, n, e = bb
    k = 1 << level
    dlat = (n - s) / k
    dlon = (e - w) / k
    t_n = n - r * dlat
    t_w = w + c * dlon
    g = GRID
    u = np.linspace(0.0, 1.0, g + 1)
    uu, vv = np.meshgrid(u, u)  # vv = 0 at north
    lat = t_n - vv * dlat
    lon = t_w + uu * dlon
    # DSM pixel-centre coords.
    fy = (n - lat) / (n - s) * DSM_PX - 0.5
    fx = (lon - w) / (e - w) * DSM_PX - 0.5
    hgt = bilinear(dsm, fy, fx) + GEOID_N
    spacing = 2.0 * HALF_SIZE_M / k / g

    # Skirts: the four edges again, dropped below the surface.
    skirt = max(8.0, 2.0 * spacing)
    edges = [(0, slice(None)), (g, slice(None)), (slice(None), 0), (slice(None), g)]
    lat_l = [lat.ravel()]
    lon_l = [lon.ravel()]
    h_l = [hgt.ravel()]
    uv_l = [np.stack([uu.ravel(), vv.ravel()], -1)]
    for ey, ex in edges:
        lat_l.append(lat[ey, ex])
        lon_l.append(lon[ey, ex])
        h_l.append(hgt[ey, ex] - skirt)
        uv_l.append(np.stack([uu[ey, ex], vv[ey, ex]], -1))
    lat_a = np.concatenate(lat_l)
    lon_a = np.concatenate(lon_l)
    h_a = np.concatenate(h_l)
    uv = np.concatenate(uv_l)

    xyz = ecef(lat_a, lon_a, h_a)
    center = ecef(np.array(t_n - dlat / 2), np.array(t_w + dlon / 2), np.array(float(hgt.mean())))
    loc = xyz - center
    # ECEF Z-up -> glTF Y-up: (x, y, z) -> (x, z, -y).
    pos = np.stack([loc[:, 0], loc[:, 2], -loc[:, 1]], -1)

    def vid(y, x):
        return y * (g + 1) + x

    idx = []
    for y in range(g):
        for x in range(g):
            a, b, cc, d = vid(y, x), vid(y, x + 1), vid(y + 1, x), vid(y + 1, x + 1)
            # Counter-clockwise seen from above (north = -v, east = +u).
            idx += [a, cc, b, b, cc, d]
    base = (g + 1) * (g + 1)
    grid_edges = [
        [vid(0, x) for x in range(g + 1)],
        [vid(g, x) for x in range(g + 1)],
        [vid(y, 0) for y in range(g + 1)],
        [vid(y, g) for y in range(g + 1)],
    ]
    for ei, top in enumerate(grid_edges):
        bot = [base + ei * (g + 1) + i for i in range(g + 1)]
        for i in range(g):
            # Two-sided-safe: emit both windings so culling never hides a skirt.
            idx += [top[i], bot[i], top[i + 1], top[i + 1], bot[i], bot[i + 1]]
            idx += [top[i], top[i + 1], bot[i], top[i + 1], bot[i + 1], bot[i]]
    idx = np.array(idx, np.uint32)
    assert len(pos) < 65536

    # Texture: crop the mosaic to this tile.
    px = mosaic.shape[0] // k
    crop = mosaic[r * px:(r + 1) * px, c * px:(c + 1) * px]
    img = Image.fromarray(crop)
    if px != TEX[level]:
        img = img.resize((TEX[level], TEX[level]), Image.LANCZOS)
    buf = io.BytesIO()
    img.save(buf, "JPEG", quality=JPEG_QUALITY, optimize=True, progressive=False)

    region = [math.radians(t_w), math.radians(t_n - dlat), math.radians(t_w + dlon),
              math.radians(t_n), float(h_a.min()), float(h_a.max())]
    return pos, uv, idx, buf.getvalue(), center, region, spacing


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", required=True)
    ap.add_argument("--cache", required=True)
    ap.add_argument("--gltf-pipeline", default="", help="path to gltf-pipeline for Draco")
    args = ap.parse_args()

    bb, dsm, mosaic = load_sources(args.cache)
    os.makedirs(os.path.join(args.out, "tiles"), exist_ok=True)

    def node(level, r, c):
        pos, uv, idx, jpeg, center, region, spacing = build_tile(level, r, c, bb, dsm, mosaic)
        name = f"tiles/{level}_{r}_{c}.glb"
        path = os.path.join(args.out, name)
        write_glb(path, pos, uv, idx, jpeg)
        if args.gltf_pipeline:
            subprocess.run([args.gltf_pipeline, "-i", path, "-o", path, "-d",
                            "--draco.compressionLevel", "10",
                            "--draco.quantizePositionBits", "16",
                            "--draco.quantizeTexcoordBits", "14"],
                           check=True, stdout=subprocess.DEVNULL)
        t = {
            "boundingVolume": {"region": region},
            "geometricError": 0.0 if level == LEVELS - 1 else 2.0 * spacing,
            # EarthView's renderer (like the M0 spike) composes Y-up->Z-up on
            # the LEFT of the tile transform: world = yUpToZUp * T * local.
            # So the ECEF centre (x, y, z) is written in the glTF Y-up frame,
            # (x, z, -y), which yUpToZUp maps back to (x, y, z). The double-
            # precision centre must live here (vertex floats stay small).
            "transform": [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0,
                          float(center[0]), float(center[2]), float(-center[1]), 1],
            "content": {"uri": name},
        }
        if level < LEVELS - 1:
            t["refine"] = "REPLACE"
            t["children"] = [node(level + 1, 2 * r + dr, 2 * c + dc)
                             for dr in (0, 1) for dc in (0, 1)]
            mins = [ch["boundingVolume"]["region"][4] for ch in t["children"]]
            maxs = [ch["boundingVolume"]["region"][5] for ch in t["children"]]
            region[4] = min([region[4]] + mins)
            region[5] = max([region[5]] + maxs)
        if level <= 1:
            print(f"  tile {name}")
        return t

    root = node(0, 0, 0)
    # 3D Tiles composes transforms down the tree (child world = parent world *
    # child transform), so rewrite each absolute tile centre relative to its
    # parent's. Bounding regions are geographic and ignore transforms.
    def relativize(t, parent_center):
        own = np.array(t["transform"][12:15])
        rel = own - parent_center
        t["transform"][12:15] = [float(v) for v in rel]
        for ch in t.get("children", []):
            relativize(ch, own)

    relativize(root, np.zeros(3))

    tileset = {
        "asset": {"version": "1.1", "tilesetVersion": "paris-sample-1",
                  "extras": {"copyright": COPYRIGHT}},
        "geometricError": 200.0,
        "root": root,
    }
    with open(os.path.join(args.out, "tileset.json"), "w") as f:
        json.dump(tileset, f, separators=(",", ":"))
    with open(os.path.join(args.out, "ATTRIBUTION.txt"), "w") as f:
        f.write(
            "EarthView Paris sample (Champ de Mars / Eiffel Tower, 2.4 km square)\n\n"
            "Contains data from IGN (Institut national de l'information geographique et\n"
            "forestiere): BD ORTHO(R) aerial photographs and MNS LiDAR HD surface model,\n"
            "retrieved from the Geoplateforme (data.geopf.fr) in November 2026.\n"
            "Licence: Licence Ouverte / Open Licence version 2.0 (Etalab)\n"
            "https://www.etalab.gouv.fr/licence-ouverte-open-licence\n\n"
            "Modified: height field triangulated, imagery draped and cut into 3D Tiles.\n")
    total = sum(os.path.getsize(os.path.join(dp, fn))
                for dp, _, fns in os.walk(args.out) for fn in fns)
    print(f"done: {total / 1e6:.1f} MB in {args.out}")


if __name__ == "__main__":
    main()
