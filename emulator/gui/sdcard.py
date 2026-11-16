#!/usr/bin/env python3
"""Virtual SD card backend for the SL6801 GUI.

The card is a raw 128 MiB FAT32 image (``run/sd.img`` by default).  The
same image is handed to QEMU through the ``sd-image`` QOM property of the
SDIO model, so anything the stock firmware writes (including formatting the
card) lands in this file.  This module therefore *always reads the FAT from
the image*; it never keeps a private filesystem format.

No third-party dependency is used: a small FAT32 reader/writer is
implemented below (BPB, FAT, directory entries, 8.3 names + LFN, cluster
chains, FSInfo).

Public API
----------
ensure_image()                 create/repair ``run/sd.img`` (128 MiB, FAT32)
SdCard(path=None)              open an image
    .list_tree()               flat recursive listing
    .tree()                    nested directory tree
    .list_dir(path)            one directory (path/parent/entries)
    .exists(path)              True if a file or directory exists
    .stats()                   capacity / used / free
    .snapshot()                everything the GUI needs in one dict
    .read_file(path)           read a file as bytes
    .add_file(path, data)      create/replace a file
    .mkdir(path)               create a directory
    .delete(path)              remove a file or directory (recursive)
    .refresh(force=False)      re-read BPB/FAT after external changes
    .format_card()             re-create the FAT32 image with mkfs.vfat

Module helpers
--------------
ensure_image(path=None)         create/repair ``run/sd.img`` (128 MiB, FAT32)
image_path()                    resolved image path
list_tree(image=None)           flat recursive listing
tree(image=None)                nested tree
list_dir(path, image=None)      one directory (path/parent/entries)
exists(path, image=None)        True if a file or directory exists
stats(image=None)               capacity / used / free
snapshot(image=None)            everything the GUI needs in one dict
add_file(path, data, image=None) create/replace a file
mkdir(path, image=None)         create a directory
delete(path, image=None)        remove a file or directory
read_file(path, image=None)     read a file as bytes
format_card(path=None)          re-create the FAT32 image with mkfs.vfat

HTTP contract (implemented in server.py)
-----------------------------------------
GET  /api/sd?path=/Music -> list_dir(path) + attached/image/stats
POST /api/sd/mkdir       -> mkdir(path + name)
POST /api/sd/delete      -> delete(path + name), recursive
POST /api/sd/upload      -> add_file(path + name) from a raw body
POST /api/sd/format      -> format_card()
GET  /api/sd/image       -> raw image download
GET  /api/sd/tree        -> snapshot() (legacy flat + nested listing)

The GUI panel is documented in ``emulator/docs/sdio.md``.
"""

from __future__ import annotations

import os
import shutil
import struct
import subprocess
import threading
import time
from dataclasses import dataclass, field
from datetime import datetime
from pathlib import Path
from typing import Iterator, Optional

# ---------------------------------------------------------------------------
# Constants
# ---------------------------------------------------------------------------

GUI_DIR = Path(__file__).resolve().parent
RUN_DIR = Path(os.environ.get("GUI_RUN_DIR", str(GUI_DIR / "run")))
IMAGE_NAME = "sd.img"

#: The virtual card is deliberately limited to 128 MiB (task requirement).
IMAGE_SIZE = 128 * 1024 * 1024
SECTOR_SIZE = 512

#: mkfs.vfat is available on the target host (Debian/Ubuntu dosfstools).
MKFS_VFAT = os.environ.get("MKFS_VFAT", "/usr/sbin/mkfs.vfat")

FAT_EOC = 0x0FFFFFFF
FAT_MASK = 0x0FFFFFFF
ATTR_READ_ONLY = 0x01
ATTR_HIDDEN = 0x02
ATTR_SYSTEM = 0x04
ATTR_VOLUME_ID = 0x08
ATTR_DIRECTORY = 0x10
ATTR_ARCHIVE = 0x20
ATTR_LFN = 0x0F

_83_ALLOWED = {
    "A", "B", "C", "D", "E", "F", "G", "H", "I", "J", "K", "L", "M",
    "N", "O", "P", "Q", "R", "S", "T", "U", "V", "W", "X", "Y", "Z",
    "0", "1", "2", "3", "4", "5", "6", "7", "8", "9",
    "$", "%", "'", "-", "_", "@", "~", "`", "!", "(", ")", "{", "}",
    "^", "#", "&",
}


# ---------------------------------------------------------------------------
# Errors
# ---------------------------------------------------------------------------

class SdError(Exception):
    """Base class for card errors."""


class SdNoSpace(SdError):
    """The image does not have enough free clusters."""


class SdFormatError(SdError):
    """The image is not a valid FAT32 filesystem."""


class SdNotFound(SdError):
    """A path does not exist on the card."""


class SdInvalidPath(SdError):
    """A path is malformed or escapes the card root."""


class SdReadOnly(SdError):
    """A write was attempted on a read-only card."""


# ---------------------------------------------------------------------------
# Small helpers
# ---------------------------------------------------------------------------

def image_path(path: Optional[os.PathLike | str] = None) -> Path:
    """Return the resolved SD image path."""
    if path is None:
        return RUN_DIR / IMAGE_NAME
    return Path(path)


def _u16(buf: bytes, off: int) -> int:
    return struct.unpack_from("<H", buf, off)[0]


def _u32(buf: bytes, off: int) -> int:
    return struct.unpack_from("<I", buf, off)[0]


def _p16(value: int) -> bytes:
    return struct.pack("<H", value & 0xFFFF)


def _p32(value: int) -> bytes:
    return struct.pack("<I", value & 0xFFFFFFFF)


def _fat_datetime(ts: Optional[float] = None) -> tuple[int, int]:
    t = time.localtime(ts if ts is not None else time.time())
    year = max(1980, min(2107, t.tm_year))
    date = ((year - 1980) << 9) | (t.tm_mon << 5) | t.tm_mday
    tm = (t.tm_hour << 11) | (t.tm_min << 5) | (t.tm_sec // 2)
    return date, tm


def _crc7(data: bytes, crc: int = 0) -> int:
    """CRC7 used by CID/CSD (polynomial x^7 + x^3 + 1 = 0x09)."""
    for byte in data:
        crc ^= byte
        for _ in range(8):
            if crc & 0x80:
                crc = ((crc << 1) ^ 0x09) & 0x7F
            else:
                crc = (crc << 1) & 0x7F
    return crc & 0x7F


def _short_checksum(name11: bytes) -> int:
    total = 0
    for byte in name11:
        total = (((total & 1) << 7) + (total >> 1) + byte) & 0xFF
    return total


def _normalize_parts(path: str | os.PathLike) -> list[str]:
    """Split a card path into safe components (no ``.``/``..``)."""
    raw = os.fspath(path).replace("\\", "/")
    parts = [p for p in raw.split("/") if p not in ("", ".")]
    if any(p == ".." for p in parts):
        raise SdInvalidPath("path escapes the card root")
    return parts


def _join_path(parts: list[str]) -> str:
    return "/".join(parts)


def _sanitize_83_part(text: str, limit: int) -> str:
    out = []
    for ch in text.upper():
        if ch in _83_ALLOWED:
            out.append(ch)
        elif ch in " .":
            continue
        else:
            out.append("_")
    return "".join(out)[:limit]


def _split_name(name: str) -> tuple[str, str]:
    """Split a long name into (base, extension) at the *last* dot."""
    name = name.strip()
    if not name:
        return "", ""
    if name in (".", ".."):
        return name, ""
    if "." in name[1:]:
        idx = name.rfind(".")
        return name[:idx], name[idx + 1:]
    return name, ""


def _make_short_name(name: str, existing: set[str]) -> tuple[bytes, str]:
    """Build a unique 11-byte 8.3 name and its printable form."""
    base, ext = _split_name(name)
    base83 = _sanitize_83_part(base, 8) or "_"
    ext83 = _sanitize_83_part(ext, 3)
    candidate = (base83.ljust(8) + ext83.ljust(3)).encode("ascii")
    printable = (base83 + (("." + ext83) if ext83 else ""))
    if candidate not in existing:
        return candidate, printable
    # Generate NAME~N.EXT
    for n in range(1, 1000000):
        suffix = f"~{n}"
        stem = base83[: max(1, 8 - len(suffix))]
        candidate = ((stem + suffix).ljust(8) + ext83.ljust(3)).encode("ascii")
        if candidate not in existing:
            return candidate, (stem + suffix + (("." + ext83) if ext83 else ""))
    raise SdNoSpace("cannot allocate a unique 8.3 name")


def _lfn_text(entry: bytes) -> str:
    raw = entry[1:11] + entry[14:26] + entry[28:32]
    units = struct.unpack("<13H", raw)
    chars = []
    for unit in units:
        if unit == 0x0000:
            break
        if unit == 0xFFFF:
            continue
        chars.append(chr(unit))
    return "".join(chars)


def _lfn_entries(long_name: str, short11: bytes) -> list[bytes]:
    """Build LFN entries in on-disk order (highest sequence first)."""
    raw = long_name.encode("utf-16-le")
    units = list(struct.unpack("<%dH" % (len(raw) // 2), raw))
    chunks = [units[i:i + 13] for i in range(0, max(1, len(units)), 13)]
    if not chunks:
        chunks = [[]]
    count = len(chunks)
    checksum = _short_checksum(short11)
    out: list[bytes] = []
    for seq in range(count, 0, -1):
        chunk = list(chunks[seq - 1])
        if len(chunk) < 13:
            chunk = chunk + [0x0000] + [0xFFFF] * (13 - len(chunk) - 1)
            chunk = chunk[:13]
        e = bytearray(32)
        e[0] = (seq & 0x1F) | (0x40 if seq == count else 0)
        e[11] = ATTR_LFN
        e[12] = 0
        e[13] = checksum
        for i in range(5):
            struct.pack_into("<H", e, 1 + i * 2, chunk[i])
        for i in range(6):
            struct.pack_into("<H", e, 14 + i * 2, chunk[5 + i])
        for i in range(2):
            struct.pack_into("<H", e, 28 + i * 2, chunk[11 + i])
        out.append(bytes(e))
    return out


def _decode_short_name(entry: bytes) -> str:
    if len(entry) < 32:
        entry = bytes(entry) + b"\x00" * (32 - len(entry))
    raw = bytearray(entry[0:11])
    if raw[0] == 0x05:
        raw[0] = 0xE5
    base = raw[0:8].decode("latin-1").rstrip()
    ext = raw[8:11].decode("latin-1").rstrip()
    # NT reserved byte carries lower-case flags.
    nt = entry[12]
    if nt & 0x08:
        base = base.lower()
    if nt & 0x10:
        ext = ext.lower()
    return base + (("." + ext) if ext else "")


# ---------------------------------------------------------------------------
# Directory entry record
# ---------------------------------------------------------------------------

@dataclass
class SdEntry:
    name: str
    path: str
    is_dir: bool
    size: int
    cluster: int
    attr: int
    mtime: int
    short_name: str
    # exact on-disk locations, used for deletion
    short_loc: tuple[int, int] = (0, 0)
    lfn_locs: list[tuple[int, int]] = field(default_factory=list)

    def as_dict(self) -> dict:
        return {
            "name": self.name,
            "path": self.path,
            "is_dir": self.is_dir,
            "size": self.size,
            "cluster": self.cluster,
            "mtime": self.mtime,
            "mtime_iso": datetime.fromtimestamp(self.mtime).isoformat(timespec="seconds")
            if self.mtime else None,
        }


# ---------------------------------------------------------------------------
# FAT32 image
# ---------------------------------------------------------------------------

class SdCard:
    """A FAT32 card image with a minimal read/write implementation."""

    def __init__(self, path: Optional[os.PathLike | str] = None, readonly: bool = False):
        self.path = image_path(path)
        self.readonly = readonly
        self._lock = threading.RLock()
        self._fh = None
        self._signature: Optional[tuple[int, int]] = None
        self._fat_dirty = False
        self._load()

    # -- lifecycle -----------------------------------------------------

    def __enter__(self) -> "SdCard":
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        self.close()

    def close(self) -> None:
        with self._lock:
            if self._fh is not None:
                try:
                    self._fh.flush()
                except OSError:
                    pass
                try:
                    self._fh.close()
                except OSError:
                    pass
                self._fh = None

    def _load(self) -> None:
        if not self.path.exists():
            raise SdNotFound(f"SD image not found: {self.path}")
        mode = "rb" if self.readonly else "rb+"
        self._fh = open(self.path, mode)
        try:
            self._read_bpb()
            self._read_fat()
            st = os.stat(self.path)
            self._signature = (st.st_size, st.st_mtime_ns)
        except Exception:
            self.close()
            raise

    def refresh(self, force: bool = False) -> bool:
        """Re-read BPB/FAT if the image changed on disk.

        QEMU (or any external formatter) may rewrite the image while the GUI
        is running.  ``list_tree()`` calls this automatically.  ``force=True``
        ignores the cached mtime/size.
        """
        with self._lock:
            try:
                st = os.stat(self.path)
            except OSError as exc:
                raise SdNotFound(f"SD image disappeared: {self.path}") from exc
            sig = (st.st_size, st.st_mtime_ns)
            if not force and sig == self._signature and self._fh is not None:
                return False
            self.close()
            self._load()
            return True

    # -- low-level I/O -------------------------------------------------

    def _read_at(self, off: int, size: int) -> bytes:
        self._fh.seek(off)
        data = self._fh.read(size)
        if len(data) != size:
            raise SdFormatError(f"short read at {off:#x} ({len(data)} != {size})")
        return data

    def _write_at(self, off: int, data: bytes) -> None:
        if self.readonly:
            raise SdReadOnly("card is read-only")
        self._fh.seek(off)
        self._fh.write(data)

    # -- BPB / FAT -----------------------------------------------------

    def _read_bpb(self) -> None:
        boot = self._read_at(0, SECTOR_SIZE)
        if boot[510:512] != b"\x55\xaa":
            raise SdFormatError("missing 0x55AA boot signature")
        self.bytes_per_sector = _u16(boot, 11)
        self.sectors_per_cluster = boot[13]
        self.reserved_sectors = _u16(boot, 14)
        self.num_fats = boot[16]
        self.root_entries = _u16(boot, 17)
        self.total_sectors_16 = _u16(boot, 19)
        self.fat_size_16 = _u16(boot, 22)
        self.total_sectors_32 = _u32(boot, 32)
        self.fat_size_32 = _u32(boot, 36)
        self.root_cluster = _u32(boot, 44)
        self.fsinfo_sector = _u16(boot, 48)
        self.backup_boot_sector = _u16(boot, 50)

        if self.bytes_per_sector not in (512, 1024, 2048, 4096):
            raise SdFormatError(f"unsupported sector size {self.bytes_per_sector}")
        if self.sectors_per_cluster == 0 or self.sectors_per_cluster & (self.sectors_per_cluster - 1):
            raise SdFormatError("invalid sectors/cluster")
        if self.num_fats == 0 or self.fat_size_32 == 0:
            raise SdFormatError("not a FAT32 image (fat_size_32 == 0)")
        if self.root_entries != 0 or self.fat_size_16 != 0:
            raise SdFormatError("FAT12/16 BPB, expected FAT32")

        self.fat_start = self.reserved_sectors * self.bytes_per_sector
        self.fat_bytes = self.fat_size_32 * self.bytes_per_sector
        self.data_start = (
            self.reserved_sectors + self.num_fats * self.fat_size_32
        ) * self.bytes_per_sector
        self.total_sectors = self.total_sectors_16 or self.total_sectors_32
        self.cluster_size = self.sectors_per_cluster * self.bytes_per_sector
        self.cluster_count = (
            self.total_sectors
            - self.reserved_sectors
            - self.num_fats * self.fat_size_32
        ) // self.sectors_per_cluster
        if self.cluster_count < 1:
            raise SdFormatError("no data clusters")
        if not (2 <= self.root_cluster < self.cluster_count + 2):
            raise SdFormatError("root cluster out of range")

    def _read_fat(self) -> None:
        data = self._read_at(self.fat_start, self.fat_bytes)
        if len(data) < (self.cluster_count + 2) * 4:
            data = data + b"\x00" * ((self.cluster_count + 2) * 4 - len(data))
        self._fat = bytearray(data)
        self._fat_dirty = False

    def _fat_get(self, cluster: int) -> int:
        if cluster * 4 + 4 > len(self._fat):
            return FAT_EOC
        return _u32(self._fat, cluster * 4) & FAT_MASK

    def _fat_set(self, cluster: int, value: int) -> None:
        if cluster * 4 + 4 > len(self._fat):
            return
        struct.pack_into("<I", self._fat, cluster * 4, value & FAT_MASK)
        self._fat_dirty = True

    def _flush_fat(self) -> None:
        if not self._fat_dirty:
            return
        payload = bytes(self._fat[: self.fat_bytes])
        if len(payload) < self.fat_bytes:
            payload += b"\x00" * (self.fat_bytes - len(payload))
        for index in range(self.num_fats):
            self._write_at(self.fat_start + index * self.fat_bytes, payload)
        self._fat_dirty = False

    def _flush_fsinfo(self) -> None:
        free_count = self._free_clusters()
        next_free = 0xFFFFFFFF
        for cluster in range(2, self.cluster_count + 2):
            if self._fat_get(cluster) == 0:
                next_free = cluster
                break
        sectors = [self.fsinfo_sector]
        if self.backup_boot_sector and self.fsinfo_sector:
            sectors.append(self.backup_boot_sector + self.fsinfo_sector)
        for sector in sectors:
            if not sector or sector >= self.total_sectors:
                continue
            off = sector * self.bytes_per_sector
            try:
                data = bytearray(self._read_at(off, self.bytes_per_sector))
            except SdFormatError:
                continue
            if _u32(data, 0) != 0x41615252 or _u32(data, 484) != 0x61417272:
                continue
            struct.pack_into("<I", data, 488, free_count)
            struct.pack_into("<I", data, 492, next_free)
            self._write_at(off, bytes(data))

    # -- cluster helpers ----------------------------------------------

    def _cluster_offset(self, cluster: int) -> int:
        return self.data_start + (cluster - 2) * self.cluster_size

    def _chain(self, start: int) -> Iterator[int]:
        cluster = start
        seen: set[int] = set()
        while 2 <= cluster < self.cluster_count + 2:
            if cluster in seen:
                raise SdFormatError("cluster chain loop")
            seen.add(cluster)
            yield cluster
            nxt = self._fat_get(cluster)
            if nxt == 0 or nxt >= 0x0FFFFFF8:
                break
            if nxt < 2 or nxt >= self.cluster_count + 2:
                break
            cluster = nxt

    def _free_clusters(self) -> int:
        return sum(
            1
            for cluster in range(2, self.cluster_count + 2)
            if self._fat_get(cluster) == 0
        )

    def _alloc_chain(self, count: int) -> list[int]:
        """Allocate *count* clusters, link them, and return the list."""
        if count <= 0:
            return []
        free: list[int] = []
        for cluster in range(2, self.cluster_count + 2):
            if self._fat_get(cluster) == 0:
                free.append(cluster)
                if len(free) == count:
                    break
        if len(free) < count:
            raise SdNoSpace(
                f"need {count} clusters, only {len(free)} free"
            )
        for i, cluster in enumerate(free):
            self._fat_set(cluster, free[i + 1] if i + 1 < len(free) else FAT_EOC)
        return free

    def _free_chain(self, start: int) -> None:
        for cluster in list(self._chain(start)):
            self._fat_set(cluster, 0)

    # -- directory helpers --------------------------------------------

    def _iter_dir_slots(self, start_cluster: int) -> Iterator[tuple[int, int, Optional[bytes]]]:
        """Yield ``(cluster, offset, raw32)``.

        ``raw32`` is ``None`` for the end-of-directory marker (first name
        byte ``0x00``); the iterator stops there.
        """
        for cluster in self._chain(start_cluster):
            data = self._read_at(self._cluster_offset(cluster), self.cluster_size)
            for off in range(0, self.cluster_size, 32):
                raw = data[off:off + 32]
                if raw[0] == 0x00:
                    yield cluster, off, None
                    return
                yield cluster, off, raw

    def _dir_entries(self, start_cluster: int, prefix: str = "") -> list[SdEntry]:
        entries: list[SdEntry] = []
        lfn_raw: list[bytes] = []
        lfn_locs: list[tuple[int, int]] = []
        for cluster, off, raw in self._iter_dir_slots(start_cluster):
            if raw is None:
                break
            first = raw[0]
            attr = raw[11]
            if first == 0xE5:
                lfn_raw = []
                lfn_locs = []
                continue
            if attr == ATTR_LFN:
                lfn_raw.append(raw)
                lfn_locs.append((cluster, off))
                continue
            if attr & ATTR_VOLUME_ID:
                lfn_raw = []
                lfn_locs = []
                continue
            short_name = _decode_short_name(raw)
            if attr & ATTR_DIRECTORY:
                if short_name in (".", ".."):
                    lfn_raw = []
                    lfn_locs = []
                    continue
            name = short_name
            if lfn_raw:
                checksum = _short_checksum(raw[0:11])
                parts = sorted(
                    ((e[0] & 0x1F, _lfn_text(e)) for e in lfn_raw),
                    key=lambda x: x[0],
                )
                if all((e[13] == checksum) for e in lfn_raw):
                    candidate = "".join(p[1] for p in parts)
                    if candidate:
                        name = candidate
            cluster_num = (_u16(raw, 20) << 16) | _u16(raw, 26)
            size = _u32(raw, 28)
            mtime = 0
            try:
                date = _u16(raw, 24)
                tm = _u16(raw, 22)
                if date:
                    mtime = int(
                        datetime(
                            1980 + ((date >> 9) & 0x7F),
                            max(1, (date >> 5) & 0x0F),
                            max(1, date & 0x1F),
                            (tm >> 11) & 0x1F,
                            (tm >> 5) & 0x3F,
                            min(59, (tm & 0x1F) * 2),
                        ).timestamp()
                    )
            except (ValueError, OverflowError):
                mtime = 0
            path = (prefix + "/" + name) if prefix else name
            entries.append(
                SdEntry(
                    name=name,
                    path=path,
                    is_dir=bool(attr & ATTR_DIRECTORY),
                    size=size,
                    cluster=cluster_num,
                    attr=attr,
                    mtime=mtime,
                    short_name=short_name,
                    short_loc=(cluster, off),
                    lfn_locs=list(lfn_locs),
                )
            )
            lfn_raw = []
            lfn_locs = []
        return entries

    def _list_slots(self, start_cluster: int) -> list[tuple[int, int, Optional[bytes]]]:
        return list(self._iter_dir_slots(start_cluster))

    def _alloc_dir_slots(self, dir_cluster: int, count: int) -> list[tuple[int, int]]:
        """Find/extend *count* consecutive free slots in a directory."""
        slots = self._list_slots(dir_cluster)
        free_run: list[tuple[int, int]] = []
        for cluster, off, raw in slots:
            free = raw is None or raw[0] in (0x00, 0xE5)
            if free:
                free_run.append((cluster, off))
                if len(free_run) == count:
                    return free_run
            else:
                free_run = []
        # No run large enough.  Fill the tail of the current last cluster
        # with deleted entries so the parser keeps walking the chain, then
        # append fresh clusters.  The whole new entry group starts at slot 0
        # of the first new cluster, so an LFN group is never split around a
        # 0x00 end-of-directory marker.
        chain = list(self._chain(dir_cluster))
        last = chain[-1]
        if free_run:
            end_cluster, end_off = free_run[-1]
            filler = b"\xe5" + b"\x00" * 31
            for off in range(end_off, self.cluster_size, 32):
                self._write_slot(end_cluster, off, filler)
        per_cluster = self.cluster_size // 32
        nclusters = (count + per_cluster - 1) // per_cluster
        new_clusters = self._alloc_chain(nclusters)
        self._fat_set(last, new_clusters[0])
        self._fat_set(new_clusters[-1], FAT_EOC)
        self._fat_dirty = True
        for cluster in new_clusters:
            self._write_at(self._cluster_offset(cluster), b"\x00" * self.cluster_size)
        result: list[tuple[int, int]] = []
        for cluster in new_clusters:
            for off in range(0, self.cluster_size, 32):
                result.append((cluster, off))
                if len(result) == count:
                    return result
        raise SdNoSpace("cannot extend directory")

    def _write_slot(self, cluster: int, off: int, raw: bytes) -> None:
        self._write_at(self._cluster_offset(cluster) + off, raw)

    def _find(self, parts: list[str]) -> tuple[Optional[SdEntry], Optional[int]]:
        """Return (entry, parent_cluster)."""
        if not parts:
            return None, None
        cluster = self.root_cluster
        prefix = ""
        parent = None
        for index, part in enumerate(parts):
            entries = self._dir_entries(cluster, prefix)
            found = None
            for entry in entries:
                if entry.name.upper() == part.upper():
                    found = entry
                    break
            if found is None:
                return None, cluster
            if index == len(parts) - 1:
                return found, cluster
            if not found.is_dir:
                return None, cluster
            cluster = found.cluster
            prefix = found.path
        return None, cluster

    def _existing_short_names(self, dir_cluster: int) -> set[str]:
        names: set[str] = set()
        for cluster, off, raw in self._iter_dir_slots(dir_cluster):
            if raw is None:
                break
            if raw[0] == 0xE5 or raw[11] == ATTR_LFN:
                continue
            names.add(raw[0:11].decode("latin-1"))
        return names

    # -- public read API ----------------------------------------------

    def list_tree(self) -> list[dict]:
        """Return a flat recursive listing (files and directories)."""
        with self._lock:
            self.refresh()
            out: list[dict] = []
            self._walk(self.root_cluster, "", out, set())
            out.sort(key=lambda e: (not e["is_dir"], e["path"].upper()))
            return out

    def _walk(self, cluster: int, prefix: str, out: list[dict], seen: set[int]) -> None:
        if cluster in seen:
            return
        seen.add(cluster)
        for entry in self._dir_entries(cluster, prefix):
            out.append(entry.as_dict())
            if entry.is_dir and entry.cluster >= 2:
                self._walk(entry.cluster, entry.path, out, seen)

    def tree(self) -> list[dict]:
        """Return a nested tree (directories have a ``children`` list)."""
        with self._lock:
            self.refresh()
            return self._tree_level(self.root_cluster, "", set())

    def _tree_level(self, cluster: int, prefix: str, seen: set[int]) -> list[dict]:
        if cluster in seen:
            return []
        seen.add(cluster)
        result = []
        for entry in self._dir_entries(cluster, prefix):
            node = entry.as_dict()
            node["children"] = (
                self._tree_level(entry.cluster, entry.path, seen)
                if entry.is_dir and entry.cluster >= 2
                else []
            )
            result.append(node)
        result.sort(key=lambda e: (not e["is_dir"], e["name"].upper()))
        return result

    def list_dir(self, path: str | os.PathLike = "/") -> dict:
        """List a single directory.

        Returns ``{"path", "parent", "entries"}``.  ``path``/``parent`` and
        every entry path are card-absolute (leading ``/``), which is the
        shape the GUI HTTP API exposes.  Raises :class:`SdNotFound` for a
        missing directory and :class:`SdError` when *path* is a file.
        """
        with self._lock:
            self.refresh()
            parts = _normalize_parts(path)
            if not parts:
                cluster = self.root_cluster
                prefix = ""
            else:
                entry, _ = self._find(parts)
                if entry is None:
                    raise SdNotFound(f"not found: {_join_path(parts)}")
                if not entry.is_dir:
                    raise SdError(f"not a directory: {_join_path(parts)}")
                cluster = entry.cluster
                prefix = entry.path

            entries: list[dict] = []
            if cluster >= 2:
                for item in self._dir_entries(cluster, prefix):
                    data = item.as_dict()
                    data["path"] = "/" + data["path"]
                    entries.append(data)
            entries.sort(key=lambda e: (not e["is_dir"], e["name"].upper()))
            parent_prefix = "/".join(parts[:-1])
            return {
                "path": "/" + prefix if prefix else "/",
                "parent": "/" + parent_prefix if parent_prefix else "/",
                "entries": entries,
            }

    def exists(self, path: str | os.PathLike = "/") -> bool:
        """Return True when *path* names a file or directory on the card."""
        with self._lock:
            self.refresh()
            parts = _normalize_parts(path)
            if not parts:
                return True
            entry, _ = self._find(parts)
            return entry is not None

    def stats(self) -> dict:
        with self._lock:
            self.refresh()
            free_clusters = self._free_clusters()
            free = free_clusters * self.cluster_size
            capacity = self.cluster_count * self.cluster_size
            used = capacity - free
            return {
                "image": str(self.path),
                "image_size": self.path.stat().st_size,
                "capacity": capacity,
                "used": used,
                "free": free,
                "cluster_size": self.cluster_size,
                "clusters": self.cluster_count,
                "free_clusters": free_clusters,
            }

    def snapshot(self) -> dict:
        """Everything ``GET /api/sd/tree`` needs in one call."""
        with self._lock:
            self.refresh()
            data = self.stats()
            data.update(
                {
                    "ok": True,
                    "formatted": True,
                    "entries": self.list_tree(),
                    "tree": self.tree(),
                    "image_limit": IMAGE_SIZE,
                }
            )
            return data

    def _entry_cluster_bytes(self, entry: SdEntry) -> bytes:
        if entry.cluster < 2 or entry.size == 0:
            return b""
        chunks = []
        for cluster in self._chain(entry.cluster):
            chunks.append(self._read_at(self._cluster_offset(cluster), self.cluster_size))
        return b"".join(chunks)[: entry.size]

    def read_file(self, path: str | os.PathLike) -> bytes:
        with self._lock:
            self.refresh()
            parts = _normalize_parts(path)
            entry, _ = self._find(parts)
            if entry is None:
                raise SdNotFound(f"not found: {_join_path(parts)}")
            if entry.is_dir:
                raise SdError(f"is a directory: {_join_path(parts)}")
            return self._entry_cluster_bytes(entry)

    # -- public write API ---------------------------------------------

    def mkdir(self, path: str | os.PathLike) -> dict:
        with self._lock:
            self.refresh()
            parts = _normalize_parts(path)
            if not parts:
                raise SdInvalidPath("empty path")
            parent = self._ensure_parent(parts[:-1])
            existing, _ = self._find(parts)
            if existing is not None:
                if existing.is_dir:
                    return existing.as_dict()
                raise SdError(f"file exists: {_join_path(parts)}")
            prefix = _join_path(parts[:-1])
            entry = self._create_entry(parent, parts[-1], is_dir=True, prefix=prefix)
            self._flush_fat()
            self._flush_fsinfo()
            return entry.as_dict()

    def _ensure_parent(self, parts: list[str]) -> int:
        cluster = self.root_cluster
        prefix = ""
        for part in parts:
            entries = self._dir_entries(cluster, prefix)
            found = None
            for entry in entries:
                if entry.name.upper() == part.upper():
                    found = entry
                    break
            if found is None:
                found = self._create_entry(cluster, part, is_dir=True, prefix=prefix)
            if not found.is_dir:
                raise SdError(f"not a directory: {found.path}")
            cluster = found.cluster
            prefix = found.path
        return cluster

    def _create_entry(self, parent_cluster: int, name: str, is_dir: bool,
                      data: bytes = b"", size: int = 0, first_cluster: int = 0,
                      prefix: str = "") -> SdEntry:
        if is_dir and first_cluster < 2:
            chain = self._alloc_chain(1)
            first_cluster = chain[0]
            self._write_at(
                self._cluster_offset(first_cluster),
                b"\x00" * self.cluster_size,
            )
        existing = self._existing_short_names(parent_cluster)
        short11, _ = _make_short_name(name, existing)
        rendered = _decode_short_name(short11)
        # Write LFN whenever the original name differs from the 8.3
        # rendering (case, length or invalid characters).
        need_lfn = name != rendered
        lfn = _lfn_entries(name, short11) if need_lfn else []
        slots = self._alloc_dir_slots(parent_cluster, len(lfn) + 1)
        date, tm = _fat_datetime()
        raw = bytearray(32)
        raw[0:11] = short11
        raw[11] = ATTR_DIRECTORY if is_dir else ATTR_ARCHIVE
        raw[12] = 0
        struct.pack_into("<H", raw, 14, tm)
        struct.pack_into("<H", raw, 16, date)
        struct.pack_into("<H", raw, 18, date)
        struct.pack_into("<H", raw, 20, (first_cluster >> 16) & 0xFFFF)
        struct.pack_into("<H", raw, 22, tm)
        struct.pack_into("<H", raw, 24, date)
        struct.pack_into("<H", raw, 26, first_cluster & 0xFFFF)
        struct.pack_into("<I", raw, 28, size)
        for i, entry in enumerate(lfn):
            cluster, off = slots[i]
            self._write_slot(cluster, off, entry)
        cluster, off = slots[len(lfn)]
        self._write_slot(cluster, off, bytes(raw))
        # Keep the end-of-directory marker after the new entry.
        next_index = len(lfn) + 1
        if next_index < len(slots):
            c2, o2 = slots[next_index]
            try:
                cur = self._read_at(self._cluster_offset(c2) + o2, 32)
                if cur[0] != 0x00:
                    self._write_slot(c2, o2, b"\x00" * 32)
            except SdFormatError:
                pass
        # Add "." and ".." for a new directory.
        if is_dir:
            self._write_dot_entries(first_cluster, parent_cluster)
        # Find the just-written entry to get its real path.
        for e in self._dir_entries(parent_cluster, prefix):
            if e.short_name.upper() == rendered.upper():
                if e.name == name or e.name.upper() == name.upper():
                    return e
        full_path = (prefix + "/" + name) if prefix else name
        return SdEntry(
            name=name, path=full_path, is_dir=is_dir, size=size,
            cluster=first_cluster, attr=raw[11], mtime=0,
            short_name=rendered,
        )

    def _write_dot_entries(self, dir_cluster: int, parent_cluster: int) -> None:
        date, tm = _fat_datetime()
        for short, target in ((b".          ", dir_cluster), (b"..         ", parent_cluster)):
            raw = bytearray(32)
            raw[0:11] = short
            raw[11] = ATTR_DIRECTORY
            struct.pack_into("<H", raw, 14, tm)
            struct.pack_into("<H", raw, 16, date)
            struct.pack_into("<H", raw, 18, date)
            struct.pack_into("<H", raw, 20, (target >> 16) & 0xFFFF)
            struct.pack_into("<H", raw, 22, tm)
            struct.pack_into("<H", raw, 24, date)
            struct.pack_into("<H", raw, 26, target & 0xFFFF)
            self._write_slot(dir_cluster, 0 if short.startswith(b".") and not short.startswith(b"..") else 32, bytes(raw))

    def add_file(self, path: str | os.PathLike, data: bytes) -> dict:
        with self._lock:
            self.refresh()
            parts = _normalize_parts(path)
            if not parts:
                raise SdInvalidPath("empty file path")
            parent = self._ensure_parent(parts[:-1])
            existing, _ = self._find(parts)
            if existing is not None:
                if existing.is_dir:
                    raise SdError(f"is a directory: {_join_path(parts)}")
                self._delete_entry(existing, parts[-1], parent)
            size = len(data)
            blocks = (size + self.cluster_size - 1) // self.cluster_size
            chain = self._alloc_chain(blocks)
            first_cluster = chain[0] if chain else 0
            # Write data and zero the tail of the last cluster.
            pos = 0
            for cluster in chain:
                chunk = data[pos:pos + self.cluster_size]
                pos += len(chunk)
                if len(chunk) < self.cluster_size:
                    chunk = chunk + b"\x00" * (self.cluster_size - len(chunk))
                self._write_at(self._cluster_offset(cluster), chunk)
            entry = self._create_entry(
                parent, parts[-1], is_dir=False, data=data,
                size=size, first_cluster=first_cluster,
                prefix=_join_path(parts[:-1]),
            )
            self._flush_fat()
            self._flush_fsinfo()
            return entry.as_dict()

    def _delete_entry(self, entry: SdEntry, name: str, parent_cluster: int) -> None:
        if entry.is_dir and entry.cluster >= 2:
            for child in self._dir_entries(entry.cluster, entry.path):
                self._delete_entry(child, child.name, entry.cluster)
        # Mark the short entry and its LFN entries as deleted.
        for cluster, off in entry.lfn_locs:
            raw = bytearray(self._read_at(self._cluster_offset(cluster) + off, 32))
            raw[0] = 0xE5
            self._write_slot(cluster, off, bytes(raw))
        cluster, off = entry.short_loc
        raw = bytearray(self._read_at(self._cluster_offset(cluster) + off, 32))
        raw[0] = 0xE5
        self._write_slot(cluster, off, bytes(raw))
        if entry.cluster >= 2:
            self._free_chain(entry.cluster)

    def delete(self, path: str | os.PathLike) -> None:
        with self._lock:
            self.refresh()
            parts = _normalize_parts(path)
            entry, parent = self._find(parts)
            if entry is None:
                raise SdNotFound(f"not found: {_join_path(parts)}")
            self._delete_entry(entry, parts[-1], parent if parent is not None else self.root_cluster)
            self._flush_fat()
            self._flush_fsinfo()

    def format_card(self) -> dict:
        with self._lock:
            self.close()
            _format_image(self.path)
            self._load()
            return self.stats()


# ---------------------------------------------------------------------------
# Image creation
# ---------------------------------------------------------------------------

def _run_mkfs(path: Path) -> None:
    mkfs = MKFS_VFAT
    if not os.path.exists(MKFS_VFAT):
        found = shutil.which("mkfs.vfat") or shutil.which("mkfs.fat")
        if not found:
            raise SdError(
                "mkfs.vfat not found (install dosfstools or set MKFS_VFAT)"
            )
        mkfs = found
    cmd = [mkfs, "-F", "32", "-n", "SMARTLINK", str(path)]
    proc = subprocess.run(cmd, capture_output=True, text=True)
    if proc.returncode != 0:
        raise SdError(
            f"mkfs.vfat failed ({proc.returncode}): {proc.stderr.strip() or proc.stdout.strip()}"
        )


def _format_image(path: Path) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    # Truncate in place instead of unlink+recreate: QEMU may already have
    # the image open, and replacing the inode would leave the emulator
    # writing to the old (unlinked) file.  This keeps the same inode.
    mode = "r+b" if path.exists() else "w+b"
    with open(path, mode) as f:
        f.truncate(0)
        f.truncate(IMAGE_SIZE)
    _run_mkfs(path)


def ensure_image(path: Optional[os.PathLike | str] = None) -> Path:
    """Create/repair the 128 MiB FAT32 image used by the SDIO model."""
    target = image_path(path)
    target.parent.mkdir(parents=True, exist_ok=True)
    valid = False
    if target.exists() and target.stat().st_size == IMAGE_SIZE:
        try:
            card = SdCard(target)
            card.stats()
            card.close()
            valid = True
        except (SdError, OSError):
            valid = False
    if not valid:
        _format_image(target)
    return target


def format_card(path: Optional[os.PathLike | str] = None) -> dict:
    target = image_path(path)
    _format_image(target)
    # The image is truncated in place, so a cached SdCard still points at
    # the right inode; just force it to re-read the fresh BPB/FAT.
    with _default_lock:
        if _default_card is not None and _default_card_path == target:
            _default_card.refresh(force=True)
            return _default_card.stats()
    card = SdCard(target)
    try:
        return card.stats()
    finally:
        card.close()


# ---------------------------------------------------------------------------
# Module-level convenience API (the shape server.py will call)
# ---------------------------------------------------------------------------

_default_card: Optional[SdCard] = None
_default_card_path: Optional[Path] = None
_default_lock = threading.Lock()


def _get_card(image: Optional[os.PathLike | str] = None) -> SdCard:
    global _default_card, _default_card_path

    target = image_path(image)
    with _default_lock:
        if _default_card is None or _default_card_path != target:
            if _default_card is not None:
                _default_card.close()
            _default_card = SdCard(target)
            _default_card_path = target
        else:
            _default_card.refresh()
        return _default_card


def list_tree(image: Optional[os.PathLike | str] = None) -> list[dict]:
    """Flat recursive listing of the default (or given) card image."""
    return _get_card(image).list_tree()


def tree(image: Optional[os.PathLike | str] = None) -> list[dict]:
    """Nested directory tree of the default (or given) card image."""
    return _get_card(image).tree()


def list_dir(path: str | os.PathLike = "/",
             image: Optional[os.PathLike | str] = None) -> dict:
    """One directory (``path``/``parent``/``entries``) of the card."""
    return _get_card(image).list_dir(path)


def exists(path: str | os.PathLike = "/",
           image: Optional[os.PathLike | str] = None) -> bool:
    """True when *path* exists on the default (or given) card image."""
    return _get_card(image).exists(path)


def stats(image: Optional[os.PathLike | str] = None) -> dict:
    return _get_card(image).stats()


def snapshot(image: Optional[os.PathLike | str] = None) -> dict:
    return _get_card(image).snapshot()


def add_file(path: str | os.PathLike, data: bytes,
             image: Optional[os.PathLike | str] = None) -> dict:
    """Create/replace a file on the default (or given) card image."""
    return _get_card(image).add_file(path, data)


def mkdir(path: str | os.PathLike,
          image: Optional[os.PathLike | str] = None) -> dict:
    """Create a directory on the default (or given) card image."""
    return _get_card(image).mkdir(path)


def delete(path: str | os.PathLike,
           image: Optional[os.PathLike | str] = None) -> None:
    """Delete a file/directory from the default (or given) card image."""
    _get_card(image).delete(path)


def read_file(path: str | os.PathLike,
              image: Optional[os.PathLike | str] = None) -> bytes:
    return _get_card(image).read_file(path)



# ---------------------------------------------------------------------------
# Tiny self-test / CLI
# ---------------------------------------------------------------------------

def _selftest(tmp: Optional[str] = None) -> int:
    import tempfile

    with tempfile.TemporaryDirectory(prefix="sd-selftest-") as td:
        img = Path(td) / "sd.img"
        ensure_image(img)
        card = SdCard(img)
        assert card.stats()["capacity"] > 0
        assert card.list_tree() == []
        card.add_file("/HELLO.TXT", b"hello sd\n")
        names = [e["name"] for e in card.list_tree()]
        assert "HELLO.TXT" in names, names
        card.add_file("/MUSIC/Long Song Name.MP3", b"ID3" + b"\x00" * 1000)
        flat = card.list_tree()
        assert any(e["name"] == "Long Song Name.MP3" for e in flat), flat
        assert card.read_file("/HELLO.TXT") == b"hello sd\n"
        card.delete("/HELLO.TXT")
        assert all(e["name"] != "HELLO.TXT" for e in card.list_tree())
        card.close()
        # Re-open: proves the listing is read back from the image, not cached.
        card2 = SdCard(img)
        assert any(e["name"] == "Long Song Name.MP3" for e in card2.list_tree())
        card2.close()
        print("sdcard selftest OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(_selftest())
