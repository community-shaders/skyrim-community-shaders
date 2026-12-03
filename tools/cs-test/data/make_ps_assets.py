"""Writes the synthetic Physical Sky assets of the ps-assets data folder (clouds-assets.toml).

A voxel cloud (VoxelClouds/TestCumulus: a few merged spheres, Modeling RGB and the packed signed distance, 3D DDS) and a local
cloud map (LocalNdf/TestDeck: a disc, Height RG and Modeling RGBA, 2D DDS). The files are small and deterministic.
Run: python tools/cs-test/data/make_ps_assets.py
"""

import json
import struct
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parent / "ps-assets" / "Textures" / "PhysicalSky"
R8G8B8A8_UNORM, R8G8_UNORM = 28, 49


def write_dds(path, pixels, fmt):
    """pixels: uint8 array, (d, h, w, c) for a volume or (h, w, c) for a 2D texture."""
    volume = pixels.ndim == 4
    depth, height, width, channels = pixels.shape if volume else (1, *pixels.shape)
    flags = 0x1 | 0x2 | 0x4 | 0x8 | 0x1000 | (0x800000 if volume else 0)  # caps, height, width, pitch, pixel format, depth
    header = struct.pack("<7I44x", 124, flags, height, width, width * channels, depth, 1)
    pixel_format = struct.pack("<2I4s5I", 32, 0x4, b"DX10", 0, 0, 0, 0, 0)
    caps = struct.pack("<4I4x", 0x1000 | (0x8 if volume else 0), 0x200000 if volume else 0, 0, 0)
    dx10 = struct.pack("<5I", fmt, 4 if volume else 3, 0, 1, 0)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(b"DDS " + header + pixel_format + caps + dx10 + np.ascontiguousarray(pixels).tobytes())


def unorm(values):
    return np.clip(np.rint(values * 255.0), 0, 255).astype(np.uint8)


def voxel_cloud():
    size = np.array([2000.0, 2000.0, 1200.0])  # metres, x y z
    w, h, d = 64, 64, 40
    z, y, x = np.meshgrid((np.arange(d) + 0.5) / d, (np.arange(h) + 0.5) / h, (np.arange(w) + 0.5) / w, indexing="ij")
    p = np.stack([x, y, z], -1) * size  # metres inside the box
    # Spheres: centre (m) and radius (m). A flat-based cumulus: a big core and towers.
    spheres = [((1000, 1000, 450), 380), ((700, 1050, 380), 300), ((1300, 950, 400), 320), ((1000, 1000, 800), 300), ((1150, 1100, 950), 200)]
    sdf = np.full(p.shape[:3], 1e9)
    for centre, radius in spheres:
        sdf = np.minimum(sdf, np.linalg.norm(p - np.array(centre), axis=-1) - radius)
    sdf = np.maximum(sdf, 120.0 - p[..., 2])  # a flat base 120 m up the box
    inside = np.clip(-sdf / 250.0, 0.0, 1.0)
    modeling = np.stack([np.where(sdf < 0, 0.35 + 0.65 * inside, 0.0), np.full(sdf.shape, 0.5), np.where(sdf < 0, 1.0, 0.0), np.ones(sdf.shape)], -1)
    # Packed distance: (y * 0.035294145 + x + z * 0.0006920431) * 4352 - 256, so x carries the coarse value and y the remainder.
    encoded = np.clip((sdf + 256.0) / 4352.0, 0.0, 1.0)
    coarse = np.floor(encoded * 255.0) / 255.0
    fine = np.clip((encoded - coarse) / 0.035294145, 0.0, 1.0)
    distance = np.stack([coarse, fine, np.zeros(sdf.shape), np.ones(sdf.shape)], -1)
    folder = ROOT / "VoxelClouds" / "TestCumulus"
    write_dds(folder / "Modeling.dds", unorm(modeling), R8G8B8A8_UNORM)
    write_dds(folder / "Distance.dds", unorm(distance), R8G8B8A8_UNORM)
    (folder / "Instance.json").write_text(json.dumps({"name": "Test Cumulus", "size": list(size), "noiseMipsEnabled": True}, indent=4) + "\n")


def local_deck():
    n = 256
    y, x = np.meshgrid((np.arange(n) + 0.5) / n * 2 - 1, (np.arange(n) + 0.5) / n * 2 - 1, indexing="ij")
    r = np.sqrt(x * x + y * y)
    disc = np.clip((0.8 - r) / 0.15, 0.0, 1.0)
    ring = 0.5 + 0.5 * np.cos(r * 18.0)  # bands, so the deck has structure to compare
    height = np.stack([np.full(r.shape, 0.1), 0.35 + 0.5 * disc * ring], -1)
    modeling = np.stack([0.4 + 0.6 * ring, np.full(r.shape, 0.5), np.ones(r.shape), disc], -1)
    folder = ROOT / "LocalNdf" / "TestDeck"
    write_dds(folder / "Height.dds", unorm(height), R8G8_UNORM)
    write_dds(folder / "Modeling.dds", unorm(modeling), R8G8B8A8_UNORM)


if __name__ == "__main__":
    voxel_cloud()
    local_deck()
