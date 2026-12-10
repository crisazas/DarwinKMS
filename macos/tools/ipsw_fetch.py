#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Fast HTTP-Range ZIP64 inspector and multi-connection downloader for macOS IPSWs.

Reads only the ZIP64 central directory over HTTP Range requests (no need to download the
full ~25 GB IPSW archive) and downloads selected members in parallel chunks with resume
and CRC32 verification.
"""

import argparse
import concurrent.futures
import http.client
import io
import os
import plistlib
import ssl
import struct
import sys
import threading
import time
import urllib.parse
import zipfile
import zlib


class HttpRangeFile(io.RawIOBase):
    """Seekable read-only file backed by HTTP Range requests (with tail caching)."""

    def __init__(self, url: str, tail_cache_bytes: int = 2 * 1024 * 1024):
        self.url = url
        parsed = urllib.parse.urlparse(url)
        self.scheme = parsed.scheme
        self.host = parsed.netloc
        self.path = parsed.path + (f"?{parsed.query}" if parsed.query else "")
        self.ctx = ssl.create_default_context()
        self.pos = 0
        self.size = self._head_size()
        self._tail_start = max(0, self.size - tail_cache_bytes)
        self._tail = self._fetch_range(self._tail_start, self.size - 1) if self.size > 0 else b""

    def _connect(self):
        if self.scheme == "https":
            return http.client.HTTPSConnection(self.host, context=self.ctx, timeout=60)
        return http.client.HTTPConnection(self.host, timeout=60)

    def _head_size(self) -> int:
        conn = self._connect()
        try:
            conn.request("HEAD", self.path, headers={"User-Agent": "DarwinKMS/1.0"})
            resp = conn.getresponse()
            resp.read()
            if resp.status not in (200, 206):
                raise RuntimeError(f"HEAD {self.url} returned HTTP {resp.status}")
            cl = resp.getheader("Content-Length")
            if not cl:
                raise RuntimeError("Missing Content-Length header")
            return int(cl)
        finally:
            conn.close()

    def _fetch_range(self, start: int, end: int) -> bytes:
        for attempt in range(5):
            conn = self._connect()
            try:
                conn.request(
                    "GET",
                    self.path,
                    headers={
                        "User-Agent": "DarwinKMS/1.0",
                        "Range": f"bytes={start}-{end}",
                    },
                )
                resp = conn.getresponse()
                data = resp.read()
                if resp.status not in (200, 206):
                    raise RuntimeError(f"GET range {start}-{end} returned HTTP {resp.status}")
                return data
            except Exception:
                if attempt == 4:
                    raise
                time.sleep(1.0 * (attempt + 1))
            finally:
                conn.close()
        raise RuntimeError("unreachable")

    def readable(self) -> bool:
        return True

    def seekable(self) -> bool:
        return True

    def tell(self) -> int:
        return self.pos

    def seek(self, offset: int, whence: int = io.SEEK_SET) -> int:
        if whence == io.SEEK_SET:
            self.pos = offset
        elif whence == io.SEEK_CUR:
            self.pos += offset
        elif whence == io.SEEK_END:
            self.pos = self.size + offset
        else:
            raise ValueError(f"Invalid whence: {whence}")
        self.pos = max(0, min(self.size, self.pos))
        return self.pos

    def read(self, n: int = -1) -> bytes:
        if self.pos >= self.size:
            return b""
        if n < 0 or self.pos + n > self.size:
            n = self.size - self.pos
        if n == 0:
            return b""
        start = self.pos
        end = start + n - 1
        if start >= self._tail_start:
            rel = start - self._tail_start
            data = self._tail[rel : rel + n]
        else:
            data = self._fetch_range(start, end)
        self.pos += len(data)
        return data

    def readinto(self, b) -> int:
        data = self.read(len(b))
        b[: len(data)] = data
        return len(data)


def local_data_offset(rf: HttpRangeFile, info: zipfile.ZipInfo) -> int:
    hdr = rf._fetch_range(info.header_offset, info.header_offset + 29)
    sig, _, _, _, _, _, _, _, _, fname_len, extra_len = struct.unpack("<IHHHHHIIIHH", hdr)
    if sig != 0x04034B50:
        raise RuntimeError(f"Bad local header signature {sig:#x} for {info.filename}")
    return info.header_offset + 30 + fname_len + extra_len


def verify_crc32(path: str, expected_crc: int) -> bool:
    crc = 0
    with open(path, "rb") as f:
        while True:
            buf = f.read(4 * 1024 * 1024)
            if not buf:
                break
            crc = zlib.crc32(buf, crc)
    return (crc & 0xFFFFFFFF) == (expected_crc & 0xFFFFFFFF)


def download_member(
    url: str,
    rf: HttpRangeFile,
    zf: zipfile.ZipFile,
    member: str,
    out_path: str,
    connections: int = 16,
    chunk_mb: int = 16,
    skip_crc: bool = False,
) -> None:
    info = zf.getinfo(member)
    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)

    if os.path.exists(out_path) and os.path.getsize(out_path) == info.file_size:
        if skip_crc or verify_crc32(out_path, info.CRC):
            print(f"[ok] {member} already present ({info.file_size / (1<<20):.1f} MiB)", flush=True)
            return
        print(f"[warn] {out_path} CRC mismatch; re-downloading", flush=True)

    if info.compress_type != zipfile.ZIP_STORED:
        print(f"[get] {member} (compressed {info.compress_size} -> {info.file_size} B)", flush=True)
        data = zf.read(member)
        with open(out_path + ".part", "wb") as f:
            f.write(data)
        os.replace(out_path + ".part", out_path)
        return

    data_off = local_data_offset(rf, info)
    total = info.file_size
    part_path = out_path + ".part"
    chunk_size = chunk_mb * 1024 * 1024

    # Pre-allocate file so parallel pwrites do not fragment
    fd = os.open(part_path, os.O_CREAT | os.O_RDWR, 0o644)
    os.ftruncate(fd, total)

    parsed = urllib.parse.urlparse(url)
    host = parsed.netloc
    req_path = parsed.path + (f"?{parsed.query}" if parsed.query else "")
    scheme = parsed.scheme
    ctx = ssl.create_default_context()

    # Build chunk ranges
    chunks = []
    off = 0
    while off < total:
        end = min(total, off + chunk_size)
        chunks.append((off, end - off))
        off = end

    done_bytes = 0
    lock = threading.Lock()
    t0 = time.monotonic()
    last_print = t0

    def fetch_chunk(item):
        nonlocal done_bytes, last_print
        rel_off, length = item
        src_start = data_off + rel_off
        src_end = src_start + length - 1
        for attempt in range(6):
            conn = (
                http.client.HTTPSConnection(host, context=ctx, timeout=60)
                if scheme == "https"
                else http.client.HTTPConnection(host, timeout=60)
            )
            try:
                conn.request(
                    "GET",
                    req_path,
                    headers={
                        "User-Agent": "DarwinKMS/1.0",
                        "Range": f"bytes={src_start}-{src_end}",
                    },
                )
                resp = conn.getresponse()
                if resp.status not in (200, 206):
                    raise RuntimeError(f"HTTP {resp.status} for range {src_start}-{src_end}")
                written = 0
                while written < length:
                    buf = resp.read(min(1024 * 1024, length - written))
                    if not buf:
                        raise EOFError(f"Short read at {rel_off + written}/{rel_off + length}")
                    os.pwrite(fd, buf, rel_off + written)
                    written += len(buf)
                    with lock:
                        done_bytes += len(buf)
                        now = time.monotonic()
                        if now - last_print >= 1.5:
                            last_print = now
                            elapsed = max(0.001, now - t0)
                            mbps = done_bytes / (1 << 20) / elapsed
                            pct = 100.0 * done_bytes / total
                            print(
                                f"  {os.path.basename(member)}: {pct:5.1f}% "
                                f"({done_bytes/(1<<20):.0f}/{total/(1<<20):.0f} MiB) @ {mbps:.1f} MiB/s",
                                flush=True,
                            )
                return
            except Exception as e:
                if attempt == 5:
                    raise RuntimeError(f"Chunk {rel_off}+{length} failed: {e}") from e
                time.sleep(1.0 * (attempt + 1))
            finally:
                conn.close()

    print(
        f"[get] {member} ({total / (1<<20):.1f} MiB, {connections} parallel connections)...",
        flush=True,
    )
    try:
        with concurrent.futures.ThreadPoolExecutor(max_workers=connections) as pool:
            futs = [pool.submit(fetch_chunk, c) for c in chunks]
            for fut in concurrent.futures.as_completed(futs):
                fut.result()
    finally:
        os.close(fd)

    elapsed = max(0.001, time.monotonic() - t0)
    print(
        f"[dl ] {os.path.basename(member)} downloaded in {elapsed:.1f}s "
        f"({total / (1<<20) / elapsed:.1f} MiB/s)",
        flush=True,
    )
    if not skip_crc:
        print(f"[crc] verifying {os.path.basename(member)}...", flush=True)
        if not verify_crc32(part_path, info.CRC):
            raise RuntimeError(f"CRC32 mismatch on {member}")
    os.replace(part_path, out_path)
    print(f"[ok ] {out_path}", flush=True)


def cmd_inspect(url: str, manifest_out: str | None) -> None:
    rf = HttpRangeFile(url)
    print(f"IPSW total size: {rf.size} bytes ({rf.size / (1<<30):.2f} GiB)")
    zf = zipfile.ZipFile(rf, "r")
    infos = zf.infolist()
    print(f"Total ZIP members: {len(infos)}")

    print("\n--- Largest members (>50 MiB) ---")
    for i in sorted(infos, key=lambda x: x.file_size, reverse=True):
        if i.file_size >= 50 * 1024 * 1024:
            print(
                f"  {i.file_size / (1<<20):9.1f} MiB  (comp={i.compress_type})  {i.filename}"
            )

    print("\n--- MacBook Air / Mac mini DeviceTrees ---")
    for i in sorted(infos, key=lambda x: x.filename):
        if "DeviceTree." in i.filename and i.filename.endswith(".im4p"):
            print(f"  {i.file_size:8d} B  {i.filename}")

    if "BuildManifest.plist" in zf.namelist():
        raw = zf.read("BuildManifest.plist")
        if manifest_out:
            os.makedirs(os.path.dirname(os.path.abspath(manifest_out)), exist_ok=True)
            with open(manifest_out, "wb") as f:
                f.write(raw)
            print(f"\nSaved BuildManifest.plist -> {manifest_out}")
        bm = plistlib.loads(raw)
        print(
            f"\nProductVersion={bm.get('ProductVersion')} "
            f"ProductBuildVersion={bm.get('ProductBuildVersion')}"
        )
        seen = set()
        for bi in bm.get("BuildIdentities", []):
            info = bi.get("Info", {})
            cfg = info.get("DeviceClass", "")
            var = info.get("Variant", "")
            m = bi.get("Manifest", {})
            os_p = m.get("OS", {}).get("Info", {}).get("Path", "")
            cos_p = m.get("Cryptex1,SystemOS", {}).get("Info", {}).get("Path", "")
            capp_p = m.get("Cryptex1,AppOS", {}).get("Info", {}).get("Path", "")
            dt_p = m.get("DeviceTree", {}).get("Info", {}).get("Path", "")
            key = (cfg, var, os_p, cos_p, capp_p, dt_p)
            if key not in seen and "Erase" in var:
                seen.add(key)
                print(
                    f"  {cfg:10s} | OS={os_p} | SysCryptex={cos_p} | AppCryptex={capp_p} | DT={dt_p}"
                )


def main() -> int:
    ap = argparse.ArgumentParser(description="Inspect and parallel-fetch macOS IPSW members")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_ins = sub.add_parser("inspect", help="Inspect remote IPSW ZIP64 layout and BuildManifest")
    p_ins.add_argument("url")
    p_ins.add_argument("--save-manifest", default=None)

    p_get = sub.add_parser("get", help="Download specific IPSW members in parallel")
    p_get.add_argument("url")
    p_get.add_argument("--out-dir", required=True)
    p_get.add_argument("--connections", type=int, default=16)
    p_get.add_argument("--chunk-mb", type=int, default=16)
    p_get.add_argument("--skip-crc", action="store_true")
    p_get.add_argument("members", nargs="+")

    args = ap.parse_args()
    if args.cmd == "inspect":
        cmd_inspect(args.url, args.save_manifest)
    elif args.cmd == "get":
        rf = HttpRangeFile(args.url)
        zf = zipfile.ZipFile(rf, "r")
        for m in args.members:
            out_path = os.path.join(args.out_dir, os.path.basename(m))
            download_member(
                args.url,
                rf,
                zf,
                m,
                out_path,
                connections=args.connections,
                chunk_mb=args.chunk_mb,
                skip_crc=args.skip_crc,
            )
    return 0


if __name__ == "__main__":
    sys.exit(main())
