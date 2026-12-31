"""End-to-end check that the openslide_bin wheel works with openslide-python.

Downloads one slide per scanner format from the OpenSlide test-data site,
verifies it against the published SHA-256, and exercises the
openslide-python API on it.  Downloads are cached across runs in
$OPENSLIDE_TESTDATA_DIR (default ~/.cache/openslide-testdata); the full set
is more than 2.3 GB.

    pip install packaging/wheelhouse/openslide_bin-*.whl openslide-python pytest
    pytest packaging/tests -v
    pytest packaging/tests -v -k "aperio or mirax"   # just the small ones
"""

import base64
import hashlib
import io
import json
import os
import shutil
import struct
import urllib.request
import zipfile
from pathlib import Path

import pytest
from PIL import Image, ImageChops

import openslide
import openslide.lowlevel
from openslide import OpenSlide
from openslide.deepzoom import DeepZoomGenerator

BASE_URL = "https://openslide.cs.cmu.edu/download/openslide-testdata/"
CACHE_DIR = Path(
    os.environ.get(
        "OPENSLIDE_TESTDATA_DIR", Path.home() / ".cache" / "openslide-testdata"
    )
)


class Case:
    def __init__(self, base, vendor, slide=None, quickhash=None, skip=None):
        self.base = base  # path relative to BASE_URL, as in index.json
        self.vendor = vendor  # expected openslide.vendor
        # File to open; for zips, the name of a file inside the archive.
        self.slide = slide or Path(base).name
        # From test/cases/*/config.yaml where upstream records it.
        self.quickhash = quickhash
        self.skip = skip

    @property
    def id(self):
        return self.base.split("/")[0]


# The smallest slide per format, except where a slightly larger one has an
# upstream quickhash to compare against.
CASES = [
    Case(
        "Aperio/CMU-1-Small-Region.svs",
        "aperio",
        quickhash="6335ea0e6cc54c2cba64bb265d3c713a50cd84484924e3a9c109558c13521d5c",
    ),
    Case(
        "DICOM/JP2K-33003-1.zip",
        "dicom",
        slide="DCM_4.dcm",
        quickhash="2431797d260ab5fab926a01f3cee1d35dbb7281f82aed46d97c5aafeff16079c",
    ),
    Case(
        "Generic-TIFF/CMU-1.tiff",
        "generic-tiff",
        quickhash="428aa6abf42c774234a463cb90e2cbf88423afc0217e46ec2e308f31e29f1a9f",
    ),
    Case(
        "Hamamatsu/CMU-1.ndpi",
        "hamamatsu",
        quickhash="f14cd7dcf9dff2b7b3551672a1f3248bd35cc4a2e57e3ca47a2b83eac9ad3987",
    ),
    Case(
        "Hamamatsu-vms/CMU-1.zip",
        "hamamatsu",
        slide="CMU-1-40x - 2010-01-12 13.24.05.vms",
        quickhash="6f461a1e85ca672477b791e1ce5155bfbeec83c28c91263cf596db82f80ec7a5",
    ),
    Case(
        "Leica/Leica-1.scn",
        "leica",
        quickhash="f600ae1d83abaa21b6fda9284ff35a51d7031f60854b5674fac88c8ac6d66298",
    ),
    Case(
        "Mirax/CMU-1-Saved-1_16.zip",
        "mirax",
        slide="CMU-1-Saved-1_16.mrxs",
        quickhash="7fa0eea07df29f449e5aa0ad5df56c5f411f6029d5293f9d68335d6add3fb00e",
    ),
    Case(
        "Philips-TIFF/Philips-4.tiff",
        "philips",
        quickhash="72fcf318a15f85a9b975c31153758d6c6f47e90a11676e7e62a1ab283da4f4c2",
    ),
    Case(
        "Trestle/CMU-1.zip",
        "trestle",
        slide="CMU-1.tif",
        quickhash="de8cb6d7ee9741ed76b08b11b68c20583d34e6e135d3586cf3000e2c7572b641",
    ),
    Case("Ventana/Ventana-1.bif", "ventana"),
    Case("Zeiss/Zeiss-5-SlidePreview-Zstd0.czi", "zeiss"),
    Case(
        "Argos/Argos-1.avs",
        "argos",
        quickhash="3f20ce64780d5aae7eeca05cfb29c6415f2a238950f7b981d982bcbb6f2d95d7",
    ),
    Case(
        "Huron/Huron-1.tif",
        "huron",
        quickhash="4648281e2c9e10ecbbc4b5674f9f12b598142cabdff8c6408ceacadc9b8be896",
    ),
    # Listed on the site but without a driver in OpenSlide 4.0.1.
    Case("Olympus/OS-2.zip", None, skip="no Olympus VSI driver in OpenSlide 4.0.1"),
]


def _params():
    for case in CASES:
        marks = [pytest.mark.skip(reason=case.skip)] if case.skip else []
        yield pytest.param(case, id=case.id, marks=marks)


@pytest.fixture(scope="session")
def index():
    with urllib.request.urlopen(BASE_URL + "index.json", timeout=60) as resp:
        return json.load(resp)


def _download(url, dest, sha256):
    if dest.exists() and _sha256(dest) == sha256:
        return
    dest.parent.mkdir(parents=True, exist_ok=True)
    part = dest.with_name(dest.name + ".part")
    with urllib.request.urlopen(url, timeout=60) as resp, open(part, "wb") as f:
        shutil.copyfileobj(resp, f, 1 << 20)
    got = _sha256(part)
    if got != sha256:
        part.unlink()
        raise AssertionError(f"{url}: SHA-256 {got}, expected {sha256}")
    part.replace(dest)


def _sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


@pytest.fixture(params=_params())
def case_slide(request, index):
    """(case, path to the file to open), downloading as needed."""
    case = request.param
    meta = index[case.base]
    archive = CACHE_DIR / case.base
    _download(BASE_URL + case.base, archive, meta["sha256"])
    if archive.suffix != ".zip":
        return case, archive

    extracted = archive.with_suffix("")
    if not extracted.is_dir():
        tmp = extracted.with_name(extracted.name + ".part")
        shutil.rmtree(tmp, ignore_errors=True)
        with zipfile.ZipFile(archive) as z:
            z.extractall(tmp)
        tmp.replace(extracted)
    matches = list(extracted.rglob(case.slide))
    assert len(matches) == 1, f"{case.slide} in {archive}: {matches}"
    return case, matches[0]


def test_library_comes_from_openslide_bin():
    import openslide_bin

    lib = Path(openslide.lowlevel._lib._name).resolve()
    assert lib.parent == Path(openslide_bin.__file__).parent.resolve()
    assert openslide.__library_version__.startswith("4.")


def _jpeg(image):
    buf = io.BytesIO()
    image.save(buf, "JPEG", quality=95)
    return buf.getvalue()


def test_vmic(tmp_path):
    """There is no public VMIC slide, so generate one."""
    size, tile = (600, 400), 256
    source = Image.radial_gradient("L").resize(size).convert("RGB")
    inner = io.BytesIO()
    with zipfile.ZipFile(inner, "w") as z:
        z.writestr(
            "slide.dzi",
            f'<Image PixelPerMicron="4" TileSize="{tile}" Overlap="0" Format="jpg">'
            f'<Size Width="{size[0]}" Height="{size[1]}"/></Image>',
        )
        z.writestr(
            "VMCF/config.osc",
            '<ObjectScanConfig><Objective Magnification="20"/></ObjectScanConfig>',
        )
        z.writestr("VMCF/overview.jpg", _jpeg(source.resize((60, 40))))
        level = source
        for n in range((max(size) - 1).bit_length(), -1, -1):
            w, h = level.size
            for y in range(0, h, tile):
                for x in range(0, w, tile):
                    box = (x, y, min(x + tile, w), min(y + tile, h))
                    z.writestr(
                        f"slide_files/{n}/{x // tile}_{y // tile}.jpg",
                        _jpeg(level.crop(box)),
                    )
            level = level.resize(((w + 1) // 2, (h + 1) // 2))
    path = tmp_path / "slide.vmic"
    with zipfile.ZipFile(path, "w") as z:
        z.writestr("Image.vmici", inner.getvalue())

    with OpenSlide(path) as slide:
        assert slide.properties[openslide.PROPERTY_NAME_VENDOR] == "PreciPoint"
        assert slide.properties[openslide.PROPERTY_NAME_OBJECTIVE_POWER] == "20"
        assert float(slide.properties[openslide.PROPERTY_NAME_MPP_X]) == 0.25
        assert slide.level_dimensions == ((600, 400), (300, 200), (150, 100))
        assert slide.associated_images["macro"].size == (60, 40)
        region = slide.read_region((0, 0), 0, size).convert("RGB")
        diff = ImageChops.difference(region, source)
        assert max(high for _, high in diff.getextrema()) < 16


def _write_mdsx(path, levels, xmls, images):
    """levels: [(scale, {(row, column): JPEG})]"""
    tables = [
        [b"<\0"],
        [xmls["Property"]],
        [images["Macro"]],
        [images["Label"]],
        [xmls["DSI0/MoticDigitalSlideImage"]],
        *(list(tiles.values()) for _, tiles in levels),
    ]
    keys = [*range(100, 105), *(105 | n << 16 for n in range(len(levels)))]
    table_offset = 84 + 16 * len(tables)
    blob_offset = table_offset + sum(4 + 10 * len(t) for t in tables)
    directory = table_data = blob_data = b""
    for key, blobs in zip(keys, tables, strict=True):
        directory += struct.pack(
            "<4I", key, 0, table_offset + len(table_data), 4 + 10 * len(blobs)
        )
        table_data += struct.pack("<I", len(blobs))
        for blob in blobs:
            table_data += struct.pack(
                "<HII", 0, blob_offset + len(blob_data), len(blob)
            )
            blob_data += blob
    path.write_bytes(b"BKIO".ljust(84, b"\0") + directory + table_data + blob_data)


def _write_mds(path, levels, xmls, images):
    """Write an OLE compound file."""
    end, none = 0xFFFFFFFE, 0xFFFFFFFF
    streams = {**xmls, **images}
    for scale, tiles in levels:
        for (row, col), jpeg in tiles.items():
            streams[f"DSI0/{scale}/{row:04}_{col:04}"] = jpeg

    def add(data, table, blob, size):
        """Append blob to data in sectors, and return the first sector."""
        first = len(table)
        count = -(-len(blob) // size)
        table += [*range(first + 1, first + count), end]
        data += blob.ljust(count * size, b"\0")
        return first

    data, fat, mini, mini_fat = bytearray(), [], bytearray(), []
    # entries: [name, type, child, next sibling, first sector, size]
    entries = [["Root Entry", 5, none, none, 0, 0]]
    storages = {"": 0}

    def add_entry(entry_path, kind, start=0, size=0):
        parent, _, name = entry_path.rpartition("/")
        if parent not in storages:
            add_entry(parent, 1)
        siblings = entries[storages[parent]]
        entries.append([name, kind, none, siblings[2], start, size])
        siblings[2] = len(entries) - 1
        if kind == 1:
            storages[entry_path] = len(entries) - 1

    for name, blob in streams.items():
        if len(blob) < 4096:
            start = add(mini, mini_fat, blob, 64)
        else:
            start = add(data, fat, blob, 512)
        add_entry(name, 2, start, len(blob))
    assert mini and data  # both kinds are tested
    entries[0][4:] = add(data, fat, mini, 512), len(mini)
    directory = b"".join(
        struct.pack(
            "<64sHBB3I36xIQ",
            name.encode("utf-16-le"),
            2 * len(name) + 2,
            kind,
            1,
            none,
            sibling,
            child,
            start,
            size,
        )
        for name, kind, child, sibling, start, size in entries
    )
    dir_start = add(data, fat, directory, 512)
    mini_fat_start = add(data, fat, struct.pack(f"<{len(mini_fat)}I", *mini_fat), 512)
    fat_start = len(fat)
    fat_sectors = -(-fat_start // 127)
    fat += [0xFFFFFFFD] * fat_sectors
    fat += [none] * (fat_sectors * 128 - len(fat))
    header = struct.pack(
        "<8s16x5H6x10I",
        b"\xd0\xcf\x11\xe0\xa1\xb1\x1a\xe1",
        *(0x3E, 3, 0xFFFE, 9, 6),
        *(0, fat_sectors, dir_start, 0, 4096),
        *(mini_fat_start, -(-len(mini_fat) // 128), end, 0, fat_start),
    )
    header += b"".join(
        struct.pack("<I", fat_start + n if n < fat_sectors else none)
        for n in range(1, 109)
    )
    path.write_bytes(header + data + struct.pack(f"<{len(fat)}I", *fat))


@pytest.mark.parametrize(
    "write, encode",
    [
        (_write_mdsx, bytes),
        (_write_mdsx, base64.b64encode),
        (_write_mds, bytes),
    ],
    ids=["mdsx", "mdsx-base64", "mds"],
)
def test_motic(tmp_path, write, encode):
    """There are no public Motic slides, so generate them."""
    size, tile = (600, 400), 256
    source = Image.radial_gradient("L").resize(size).convert("RGB")
    # The last level is scaled to fit one tile, not by a power of 2.
    scales = (1, 0.5, 0.426667)
    levels, layers = [], ""
    for n, scale in enumerate(scales):
        w, h = round(size[0] * scale), round(size[1] * scale)
        cols, rows = -(-w // tile), -(-h // tile)
        padded = Image.new("RGB", (cols * tile, rows * tile), "white")
        padded.paste(source.resize((w, h)))
        levels.append(
            (
                f"{scale:.6f}",
                {
                    (y, x): _jpeg(
                        padded.crop(
                            (x * tile, y * tile, (x + 1) * tile, (y + 1) * tile)
                        )
                    )
                    for y in range(rows)
                    for x in range(cols)
                },
            )
        )
        layers += (
            f'<Layer{n}><Rows value="{rows}"/><Cols value="{cols}"/>'
            f'<Scale value="{scale:.6f}"/></Layer{n}>'
        )

    def xml(body):
        text = f'<?xml version="1.0" encoding="utf-16" ?>{body}\r\n'
        return encode(text.encode("utf-16-le") + bytes(64))

    xmls = {
        "Property": xml(
            '<Property><ScanObjective value="40"/><Scale value="0.25"/>'
            '<Barcode value="B1"/><scan.ScanPath value="D:\\\u5207\u7247.mdsx"/>'
            "</Property>"
        ),
        "DSI0/MoticDigitalSlideImage": xml(
            "<MoticDigitalSlideImage><Property/><ImageMatrix>"
            f'<Width value="{size[0]}"/><Height value="{size[1]}"/>'
            f'<CellWidth value="{tile}"/><CellHeight value="{tile}"/>'
            f'<LayerCount value="{len(scales)}"/>{layers}'
            "</ImageMatrix></MoticDigitalSlideImage>"
        ),
    }
    images = {
        "Macro": _jpeg(source.resize((60, 40))),
        "Label": _jpeg(source.resize((30, 20))),
    }
    path = tmp_path / "slide"
    write(path, levels, xmls, images)

    with OpenSlide(path) as slide:
        props = slide.properties
        assert props[openslide.PROPERTY_NAME_VENDOR] == "motic"
        assert props[openslide.PROPERTY_NAME_OBJECTIVE_POWER] == "40"
        assert float(props[openslide.PROPERTY_NAME_MPP_X]) == 0.25
        assert props["openslide.barcode"] == "B1"
        assert props["motic.scan.ScanPath"] == "D:\\\u5207\u7247.mdsx"
        assert slide.level_dimensions == ((600, 400), (300, 200), (256, 171))
        assert slide.level_downsamples == pytest.approx((1, 2, 1 / 0.426667))
        assert slide.associated_images["macro"].size == (60, 40)
        assert slide.associated_images["label"].size == (30, 20)
        for level, dimensions in enumerate(slide.level_dimensions):
            region = slide.read_region((0, 0), level, dimensions).convert("RGB")
            diff = ImageChops.difference(region, source.resize(dimensions))
            assert max(high for _, high in diff.getextrema()) < 16


def test_slide(case_slide):
    case, path = case_slide

    assert OpenSlide.detect_format(path) == case.vendor

    with OpenSlide(path) as slide:
        props = slide.properties
        assert props[openslide.PROPERTY_NAME_VENDOR] == case.vendor
        if case.quickhash:
            assert props[openslide.PROPERTY_NAME_QUICKHASH1] == case.quickhash

        # Pyramid geometry.
        assert slide.level_count >= 1
        assert len(slide.level_dimensions) == slide.level_count
        assert len(slide.level_downsamples) == slide.level_count
        assert slide.dimensions == slide.level_dimensions[0]
        assert slide.level_downsamples[0] == pytest.approx(1.0)
        assert all(w > 0 and h > 0 for w, h in slide.level_dimensions)
        assert list(slide.level_downsamples) == sorted(slide.level_downsamples)

        # Read at the centre of level 0, which forces tile decoding.
        w, h = slide.dimensions
        size = (256, 256)
        region = slide.read_region((w // 2, h // 2), 0, size)
        assert region.mode == "RGBA"
        assert region.size == size

        # Whole lowest-resolution level, capped so huge slides stay cheap.
        top = slide.level_count - 1
        tw, th = slide.level_dimensions[top]
        region = slide.read_region((0, 0), top, (min(tw, 2048), min(th, 2048)))
        assert region.size == (min(tw, 2048), min(th, 2048))

        thumb = slide.get_thumbnail((512, 512))
        assert thumb.mode == "RGB"
        assert max(thumb.size) <= 512 and min(thumb.size) > 0

        for name, image in slide.associated_images.items():
            assert image.mode == "RGBA", name
            assert image.size[0] > 0 and image.size[1] > 0, name

        # color_profile is None or a PIL ImageCmsProfile; just make sure the
        # accessor doesn't raise.
        slide.color_profile

        dz = DeepZoomGenerator(slide, tile_size=254, overlap=1)
        assert dz.level_count > 0
        tile = dz.get_tile(dz.level_count - 1, (0, 0))
        assert tile.size[0] > 0 and tile.size[1] > 0
