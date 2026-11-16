"""Host audio pipeline for the SL6801 emulator.

The QEMU audio model streams raw interleaved PCM over a QEMU chardev
socket (``-chardev socket,id=audio0,...,server=on,wait=off``).  A short
text header announces the format::

    SL6801-AUDIO 1 48000 2 16\n
    <raw S16LE frames follow>

This module consumes that stream and fans it out to three sinks:

* ``WavCapture`` -- always on, zero dependencies, used by tests and by the
  "download audio" button;
* ``Speaker``    -- optional live playback through miniaudio (a single
  cross-platform library that dlopens ALSA/PulseAudio on Linux and uses
  WASAPI/CoreAudio on Windows/macOS);
* browser clients over a tiny WebSocket endpoint (``/ws/audio``) so the
  GUI can embed the firmware sound into a video recording.

The module never hard-depends on an audio library: if ``miniaudio`` is
missing or no device can be opened, live playback degrades to WAV-only
and the reason is reported in :meth:`AudioEngine.status`.
"""

from __future__ import annotations

import array
import base64
import hashlib
import json
import queue
import socket
import struct
import threading
import time
from pathlib import Path

DEFAULT_RATE = 48000
DEFAULT_CHANNELS = 2
DEFAULT_BITS = 16
HEADER_MAGIC = b"SL6801-AUDIO"

# Keep at most this much audio in the speaker ring.  Anything older is
# dropped so a stalled or restarted sink cannot build a growing delay.
RING_SECONDS = 1.0
PREBUFFER_SECONDS = 0.06

WAV_MAX_BYTES = 256 * 1024 * 1024

_WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"


def parse_header(raw: bytes):
    """Parse ``SL6801-AUDIO 1 <rate> <channels> <bits>``.

    Returns ``(rate, channels, bits)`` or ``None`` when the line is not a
    valid header.
    """
    try:
        line = raw.decode("ascii", "replace").strip()
    except Exception:  # noqa: BLE001 - defensive, bytes always decode
        return None
    parts = line.split()
    if len(parts) != 5 or parts[0] != HEADER_MAGIC.decode():
        return None
    try:
        version, rate, channels, bits = (int(p) for p in parts[1:])
    except ValueError:
        return None
    if version != 1 or not (8000 <= rate <= 192000) or channels not in (1, 2) or bits != 16:
        return None
    return rate, channels, bits


class PcmRing:
    """Bounded byte ring shared between the reader and the speaker."""

    def __init__(self, frame_bytes: int, rate: int, seconds: float = RING_SECONDS):
        self.frame_bytes = max(1, frame_bytes)
        self.capacity = int(rate * frame_bytes * seconds)
        self._buf = bytearray()
        self._lock = threading.Lock()
        self.dropped = 0

    def write(self, data: bytes) -> None:
        if not data:
            return
        with self._lock:
            self._buf.extend(data)
            over = len(self._buf) - self.capacity
            if over > 0:
                del self._buf[:over]
                self.dropped += over

    def read(self, size: int) -> bytes:
        with self._lock:
            out = bytes(self._buf[:size])
            del self._buf[: len(out)]
            return out

    def trim(self, keep: int) -> int:
        """Drop the oldest bytes so at most ``keep`` remain."""
        with self._lock:
            over = len(self._buf) - max(0, keep)
            if over > 0:
                del self._buf[:over]
                self.dropped += over
                return over
            return 0

    def fill(self) -> int:
        with self._lock:
            return len(self._buf)

    def clear(self) -> None:
        with self._lock:
            self._buf.clear()


class WavCapture:
    """Streaming RIFF/WAVE writer (S16LE, little endian)."""

    def __init__(self, path: Path, rate: int, channels: int, bits: int = 16):
        self.path = Path(path)
        self.rate = rate
        self.channels = channels
        self.bits = bits
        self.frames = 0
        self.error: str | None = None
        self._fh = None
        self._lock = threading.Lock()

    def open(self) -> None:
        self.path.parent.mkdir(parents=True, exist_ok=True)
        self._fh = open(self.path, "wb")
        self._fh.write(b"\x00" * 44)
        self._fh.flush()

    def write(self, data: bytes) -> None:
        if self._fh is None or self.error:
            return
        with self._lock:
            if self.frames * self.channels * (self.bits // 8) + len(data) > WAV_MAX_BYTES:
                self.error = "capture limit reached"
                return
            try:
                self._fh.write(data)
                self.frames += len(data) // (self.channels * (self.bits // 8))
                self._fh.flush()
            except OSError as exc:  # noqa: BLE001 - disk full etc.
                self.error = str(exc)

    def close(self) -> None:
        with self._lock:
            if self._fh is None:
                return
            block_align = self.channels * (self.bits // 8)
            byte_rate = self.rate * block_align
            data_bytes = self.frames * block_align
            self._fh.seek(0)
            self._fh.write(
                b"RIFF"
                + struct.pack("<I", 36 + data_bytes)
                + b"WAVE"
                + b"fmt "
                + struct.pack("<IHHIIHH", 16, 1, self.channels, self.rate, byte_rate, block_align, self.bits)
                + b"data"
                + struct.pack("<I", data_bytes)
            )
            self._fh.flush()
            try:
                self._fh.truncate(44 + data_bytes)
            except OSError:
                pass
            self._fh.close()
            self._fh = None

    @property
    def seconds(self) -> float:
        return self.frames / float(self.rate) if self.rate else 0.0


class Speaker:
    """Live playback through miniaudio (optional dependency)."""

    def __init__(self, ring: PcmRing, rate: int, channels: int, gain: float = 1.0):
        self.ring = ring
        self.rate = rate
        self.channels = channels
        self.gain = gain
        self.device = None
        self.backend: str | None = None
        self.error: str | None = None
        self._ma = None

    def start(self) -> bool:
        if self.device is not None:
            return True
        try:
            import miniaudio  # noqa: PLC0415 - optional dependency
        except Exception as exc:  # noqa: BLE001 - ImportError and friends
            self.error = f"miniaudio unavailable: {exc}"
            return False
        self._ma = miniaudio
        try:
            device = miniaudio.PlaybackDevice(
                output_format=miniaudio.SampleFormat.SIGNED16,
                nchannels=self.channels,
                sample_rate=self.rate,
                buffersize_msec=60,
                app_name="SL6801",
            )
            device.start(self._generator)
        except Exception as exc:  # noqa: BLE001 - no device / backend error
            self.error = f"playback failed: {exc}"
            self.device = None
            return False
        self.device = device
        self.backend = getattr(device, "backend", None)
        self.error = None
        return True

    def _generator(self, nframes: int):
        need = nframes * self.channels * 2
        # Bound the delay: if the sink fell behind, keep ~2 periods only.
        if self.ring.fill() > need * 6:
            self.ring.trim(need * 2)
        data = self.ring.read(need)
        if len(data) < need:
            data += b"\x00" * (need - len(data))
        if self.gain < 0.999:
            data = _scale_s16(data, self.gain)
        yield data

    def stop(self) -> None:
        device, self.device = self.device, None
        if device is not None:
            try:
                device.close()
            except Exception:  # noqa: BLE001 - best effort
                pass

    @property
    def playing(self) -> bool:
        return self.device is not None


class AudioEngine:
    """Owns the PCM connection, the capture file and all consumers."""

    def __init__(self, host: str = "127.0.0.1", port: int | None = None,
                 run_dir: Path | None = None, source: socket.socket | None = None):
        self.host = host
        self.port = port
        self.source = source
        self.rate = DEFAULT_RATE
        self.channels = DEFAULT_CHANNELS
        self.bits = DEFAULT_BITS

        base = Path(run_dir) if run_dir else Path(".")
        self.wav_path = base / "audio" / "capture.wav"
        self.wav = WavCapture(self.wav_path, self.rate, self.channels, self.bits)

        self.ring = PcmRing(self.channels * (self.bits // 8), self.rate)
        self.speaker = Speaker(self.ring, self.rate, self.channels)
        self.volume = 100

        self._lock = threading.Lock()
        self._subs: set[queue.Queue] = set()
        self._stop = threading.Event()
        self._thread: threading.Thread | None = None
        self._conn: socket.socket | None = None

        self._enabled = False
        self.connected = False
        self.bytes_total = 0
        self.started_at = time.time()
        self.last_error: str | None = None

    # -- lifecycle -------------------------------------------------------

    def start(self) -> None:
        if self._thread is not None:
            return
        try:
            self.wav.open()
        except OSError as exc:  # noqa: BLE001
            self.last_error = f"wav open failed: {exc}"
        self._stop.clear()
        self._thread = threading.Thread(target=self._run, name="sl6801-audio", daemon=True)
        self._thread.start()

    def stop(self) -> None:
        self._stop.set()
        with self._lock:
            conn = self._conn
        if conn is not None:
            try:
                conn.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            try:
                conn.close()
            except OSError:
                pass
        thread, self._thread = self._thread, None
        if thread is not None:
            thread.join(timeout=2.0)
        self.speaker.stop()
        self.wav.close()
        self.connected = False

    # -- audio switch ----------------------------------------------------

    def set_enabled(self, enabled: bool) -> dict:
        enabled = bool(enabled)
        self._enabled = enabled
        if enabled:
            ok = self.speaker.start()
            if not ok:
                self.last_error = self.speaker.error
        else:
            self.speaker.stop()
        return self.status()

    @property
    def enabled(self) -> bool:
        return self._enabled

    def set_volume(self, value) -> dict:
        """Host playback gain 0..100.

        Until the firmware DAC gain is modelled this scales the PCM that
        reaches the speaker only; the WebSocket tap stays unattenuated so
        the spectrum analyser and recordings always see the full signal.
        """
        try:
            volume = int(value)
        except (TypeError, ValueError) as exc:
            raise ValueError("volume must be an integer 0..100") from exc
        volume = max(0, min(100, volume))
        self.volume = volume
        self.speaker.gain = volume / 100.0
        return self.status()

    # -- status ----------------------------------------------------------

    def status(self) -> dict:
        return {
            "enabled": self._enabled,
            "volume": self.volume,
            "connected": self.connected,
            "playing": self.speaker.playing,
            "backend": self.speaker.backend,
            "error": self.last_error or (None if self._enabled else None),
            "rate": self.rate,
            "channels": self.channels,
            "bits": self.bits,
            "seconds": round(self.wav.seconds, 3),
            "bytes": self.bytes_total,
            "wav": str(self.wav_path),
            "wav_error": self.wav.error,
            "listeners": self._listeners_count(),
            "ring_bytes": self.ring.fill(),
        }

    def _listeners(self) -> list[queue.Queue]:
        with self._lock:
            return list(self._subs)

    def _listeners_count(self) -> int:
        with self._lock:
            return len(self._subs)

    # -- stream reader ---------------------------------------------------

    def _connect(self) -> socket.socket | None:
        if self.source is not None:
            return self.source
        if self.port is None:
            return None
        sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        try:
            sock.settimeout(1.0)
            sock.connect((self.host, self.port))
            sock.settimeout(0.5)
            return sock
        except OSError:
            try:
                sock.close()
            except OSError:
                pass
            return None

    def _read_format(self, conn: socket.socket) -> bytes:
        """Read the optional format header; return leftover PCM bytes."""
        buf = b""
        deadline = time.time() + 1.0
        while b"\n" not in buf and len(buf) < 64 and time.time() < deadline:
            try:
                chunk = conn.recv(64 - len(buf))
            except socket.timeout:
                break
            except OSError:
                break
            if not chunk:
                break
            buf += chunk
        if b"\n" in buf:
            line, rest = buf.split(b"\n", 1)
            fmt = parse_header(line + b"\n")
            if fmt is not None:
                rate, channels, bits = fmt
                if (rate, channels, bits) != (self.rate, self.channels, self.bits):
                    self._apply_format(rate, channels, bits)
                return rest
        # No header: the buffered bytes already are PCM.
        return buf

    def _apply_format(self, rate: int, channels: int, bits: int) -> None:
        self.rate, self.channels, self.bits = rate, channels, bits
        frame_bytes = channels * (bits // 8)
        self.ring = PcmRing(frame_bytes, rate)
        self.speaker.ring = self.ring
        self.speaker.rate = rate
        self.speaker.channels = channels
        self.wav.close()
        self.wav = WavCapture(self.wav_path, rate, channels, bits)
        try:
            self.wav.open()
        except OSError as exc:  # noqa: BLE001
            self.last_error = f"wav open failed: {exc}"

    def _run(self) -> None:
        backoff = 0.2
        while not self._stop.is_set():
            conn = self._connect()
            if conn is None:
                self.connected = False
                if self._stop.wait(0.5):
                    return
                continue
            with self._lock:
                self._conn = conn
            self.connected = True
            self.last_error = None
            try:
                leftover = self._read_format(conn)
                if leftover:
                    self._ingest(leftover)
                while not self._stop.is_set():
                    try:
                        chunk = conn.recv(4096)
                    except socket.timeout:
                        continue
                    except OSError as exc:
                        self.last_error = f"read: {exc}"
                        break
                    if not chunk:
                        self.last_error = "source closed"
                        break
                    self._ingest(chunk)
            finally:
                self.connected = False
                with self._lock:
                    self._conn = None
                try:
                    conn.close()
                except OSError:
                    pass
            if self._stop.wait(backoff):
                return

    def _ingest(self, data: bytes) -> None:
        self.bytes_total += len(data)
        self.ring.write(data)
        self.wav.write(data)
        for q in self._listeners():
            try:
                q.put_nowait(data)
            except queue.Full:
                try:
                    q.get_nowait()
                    q.put_nowait(data)
                except (queue.Empty, queue.Full):
                    pass

    # -- browser stream (WebSocket) --------------------------------------

    def serve_websocket(self, handler) -> bool:
        """Hijack an ``BaseHTTPRequestHandler`` connection for /ws/audio."""
        key = handler.headers.get("Sec-WebSocket-Key")
        if not key:
            handler.send_error(400, "missing Sec-WebSocket-Key")
            return False
        accept = base64.b64encode(
            hashlib.sha1((key + _WS_GUID).encode("ascii")).digest()
        ).decode("ascii")
        response = (
            "HTTP/1.1 101 Switching Protocols\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            f"Sec-WebSocket-Accept: {accept}\r\n\r\n"
        )
        sock = handler.connection
        try:
            sock.sendall(response.encode("ascii"))
        except OSError:
            return False
        handler.close_connection = True

        q: queue.Queue = queue.Queue(maxsize=64)
        closed = threading.Event()
        send_lock = threading.Lock()
        with self._lock:
            self._subs.add(q)
        reader = threading.Thread(
            target=_ws_client_reader,
            args=(sock, closed, send_lock),
            name="sl6801-ws-rx",
            daemon=True,
        )
        reader.start()
        try:
            # Tell the client how the binary frames are encoded.
            meta = json.dumps(
                {"rate": self.rate, "channels": self.channels, "bits": self.bits, "format": "s16le"}
            ).encode("utf-8")
            with send_lock:
                sock.sendall(_ws_frame(meta, opcode=0x1))
            while not closed.is_set():
                try:
                    data = q.get(timeout=1.0)
                except queue.Empty:
                    # Keeps NAT/proxies alive and flushes a dead peer.
                    try:
                        with send_lock:
                            sock.sendall(_ws_frame(b"", opcode=0x9))
                    except OSError:
                        break
                    continue
                try:
                    with send_lock:
                        sock.sendall(_ws_frame(data, opcode=0x2))
                except OSError:
                    break
        finally:
            closed.set()
            with self._lock:
                self._subs.discard(q)
            try:
                sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
        return True


def _read_exact(sock: socket.socket, size: int) -> bytes:
    buf = b""
    while len(buf) < size:
        chunk = sock.recv(size - len(buf))
        if not chunk:
            raise OSError("peer closed")
        buf += chunk
    return buf


def _ws_client_reader(sock: socket.socket, closed: threading.Event,
                      send_lock: threading.Lock) -> None:
    """Minimal client frame reader: handles close/ping, ignores the rest."""
    try:
        sock.settimeout(5.0)
        while not closed.is_set():
            try:
                hdr = _read_exact(sock, 2)
            except socket.timeout:
                continue
            opcode = hdr[0] & 0x0F
            length = hdr[1] & 0x7F
            if length == 126:
                length = struct.unpack(">H", _read_exact(sock, 2))[0]
            elif length == 127:
                length = struct.unpack(">Q", _read_exact(sock, 8))[0]
            mask = _read_exact(sock, 4) if hdr[1] & 0x80 else None
            payload = _read_exact(sock, length) if length else b""
            if mask:
                payload = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
            if opcode == 0x8:  # close
                try:
                    with send_lock:
                        sock.sendall(_ws_frame(b"", opcode=0x8))
                except OSError:
                    pass
                break
            if opcode == 0x9:  # ping
                try:
                    with send_lock:
                        sock.sendall(_ws_frame(payload, opcode=0xA))
                except OSError:
                    break
    except (OSError, ValueError):
        pass
    finally:
        closed.set()


def _scale_s16(data: bytes, gain: float) -> bytes:
    if gain <= 0.0:
        return b"\x00" * len(data)
    samples = array.array("h")
    samples.frombytes(data[: len(data) & ~1])
    for i, value in enumerate(samples):
        samples[i] = int(value * gain)
    return samples.tobytes()


def _ws_frame(payload: bytes, opcode: int = 0x2) -> bytes:
    header = bytearray([0x80 | opcode])
    n = len(payload)
    if n < 126:
        header.append(n)
    elif n < 65536:
        header.append(126)
        header += struct.pack(">H", n)
    else:
        header.append(127)
        header += struct.pack(">Q", n)
    return bytes(header) + payload
