#!/usr/bin/env python3
"""
Concorso PC bridge (Windows)

Legge il brano in riproduzione dal sistema (Spotify, YouTube nel browser,
foobar, VLC... qualsiasi app che usa i controlli multimediali di Windows) e lo
invia alla scheda XIAO RP2040 via USB seriale:

    STATUS|titolo|artista|secondi_trascorsi|durata|playing|livello

Il livello (0-255) e' il picco audio dell'uscita predefinita di Windows e
pilota gli effetti VU Meter / Spectrum / Beat Pulse e l'equalizzatore OLED.

Uso:
    python concorso_pc.py                  # avvia il ponte (porta rilevata da sola)
    python concorso_pc.py --port COM5      # porta a mano
    python concorso_pc.py --list           # elenca le porte seriali
    python concorso_pc.py --calibrate      # calibrazione tasti/LED sulla scheda
    python concorso_pc.py --reset-calibration
    python concorso_pc.py --demo on|off    # canzone di prova sulla scheda
    python concorso_pc.py --no-level       # non inviare il livello audio

Tasti multimediali: se il core della scheda non sa inviarli via USB, la scheda manda
"MEDIA|codice|1/0" sulla seriale e questo programma preme il tasto (volume, play, ...).

IMPORTANTE: chiudi il Monitor Seriale di Arduino IDE, altrimenti la porta e' occupata.
"""

import argparse
import asyncio
import sys
import threading
import time
from datetime import datetime, timezone

try:
    import serial
    import serial.tools.list_ports
except ImportError:
    sys.exit("Manca pyserial:  pip install pyserial")

# --- Windows media session (GSMTC): prima il pacchetto winrt, poi winsdk -----
SessionManager = None
PlaybackStatus = None
try:
    from winrt.windows.media.control import (
        GlobalSystemMediaTransportControlsSessionManager as SessionManager,
        GlobalSystemMediaTransportControlsSessionPlaybackStatus as PlaybackStatus,
    )
except ImportError:
    try:
        from winsdk.windows.media.control import (
            GlobalSystemMediaTransportControlsSessionManager as SessionManager,
            GlobalSystemMediaTransportControlsSessionPlaybackStatus as PlaybackStatus,
        )
    except ImportError:
        pass

KNOWN_VIDS = {0x2E8A, 0x2886}  # Raspberry Pi (RP2040) e Seeed

# codice HID "consumer" inviato dalla scheda -> virtual-key di Windows
HID_TO_VK = {
    0xCD: 0xB3,  # play/pausa
    0xB5: 0xB0,  # traccia successiva
    0xB6: 0xB1,  # traccia precedente
    0xB7: 0xB2,  # stop
    0xE2: 0xAD,  # muto
    0xE9: 0xAF,  # volume +
    0xEA: 0xAE,  # volume -
}
REPEATING = {0xE9, 0xEA}  # il volume si ripete finche' il tasto e' premuto
MAX_FIELD = 90


# ----------------------------------------------------------------- porta seriale
def list_ports():
    ports = list(serial.tools.list_ports.comports())
    if not ports:
        print("Nessuna porta seriale trovata.")
    for p in ports:
        vid = f"{p.vid:04X}" if p.vid is not None else "----"
        pid = f"{p.pid:04X}" if p.pid is not None else "----"
        mark = "  <-- probabile scheda" if p.vid in KNOWN_VIDS else ""
        print(f"{p.device:8} VID:PID={vid}:{pid}  {p.description}{mark}")


def find_port(preferred):
    if preferred:
        return preferred
    candidates = [p for p in serial.tools.list_ports.comports() if p.vid in KNOWN_VIDS]
    if candidates:
        return candidates[0].device
    return None


def open_serial(preferred):
    while True:
        port = find_port(preferred)
        if port:
            try:
                ser = serial.Serial(port, 115200, timeout=0, write_timeout=1)
                print(f"Collegato a {port}")
                time.sleep(1.5)  # la scheda ha bisogno di un attimo dopo l'apertura
                return ser
            except (serial.SerialException, OSError) as exc:
                print(f"Impossibile aprire {port}: {exc}  (e' aperto il Monitor Seriale?)")
        else:
            print("Scheda non trovata. Collegala oppure usa --port COMx (vedi --list).")
        time.sleep(2)


def send_line(ser, line):
    ser.write((line + "\n").encode("utf-8", errors="replace"))


# ------------------------------------------------------------ tasti multimediali
def press_vk(vk):
    if sys.platform != "win32":
        return
    import ctypes
    user32 = ctypes.windll.user32
    user32.keybd_event(vk, 0, 0, 0)
    user32.keybd_event(vk, 0, 2, 0)  # KEYEVENTF_KEYUP


class MediaKeys:
    """Legge le righe MEDIA|codice|1/0 dalla scheda e preme i tasti multimediali."""

    def __init__(self):
        self.buf = b""
        self.held = {}  # codice -> prossimo istante di ripetizione

    def poll(self, ser, now):
        data = ser.read(ser.in_waiting or 0)
        if data:
            self.buf += data
            self.buf = self.buf[-512:]
            while b"\n" in self.buf:
                raw, self.buf = self.buf.split(b"\n", 1)
                self._handle(raw.decode("ascii", errors="ignore").strip(), now)
        for code, due in list(self.held.items()):
            if now >= due:
                press_vk(HID_TO_VK[code])
                self.held[code] = now + 0.08

    def _handle(self, line, now):
        parts = line.split("|")
        if len(parts) != 3 or parts[0] != "MEDIA":
            return
        try:
            code = int(parts[1])
        except ValueError:
            return
        vk = HID_TO_VK.get(code)
        if vk is None:
            return
        if parts[2] == "1":
            press_vk(vk)
            if code in REPEATING:
                self.held[code] = now + 0.4
        else:
            self.held.pop(code, None)


# ------------------------------------------------------------------ livello audio
class LevelMeter:
    """Picco dell'uscita audio di default (pycaw), letto in un thread dedicato
    (COM e WinRT non vanno d'accordo nello stesso thread)."""

    def __init__(self, gain):
        self.gain = gain
        self.level = 0
        self.ok = False
        self._stop = False
        self._thread = threading.Thread(target=self._run, daemon=True)
        self._thread.start()

    def stop(self):
        self._stop = True

    def _run(self):
        try:
            from ctypes import POINTER, cast
            from comtypes import CLSCTX_ALL
            from pycaw.pycaw import AudioUtilities, IAudioMeterInformation

            dev = AudioUtilities.GetSpeakers()
            dev = getattr(dev, "_dev", dev)
            iface = dev.Activate(IAudioMeterInformation._iid_, CLSCTX_ALL, None)
            meter = cast(iface, POINTER(IAudioMeterInformation))
            self.ok = True
            while not self._stop:
                peak = float(meter.GetPeakValue())
                v = min(1.0, peak * self.gain) ** 0.7
                self.level = int(v * 255)
                time.sleep(0.03)
        except Exception as exc:  # noqa: BLE001
            self.ok = False
            self.level = 0
            print(f"Livello audio non disponibile ({exc}). "
                  "La scheda usera' un battito simulato.")


# ------------------------------------------------------------------ brano attuale
def clean(text):
    text = (text or "").replace("|", " ").replace("\r", " ").replace("\n", " ").strip()
    return text[:MAX_FIELD]


async def read_media(manager):
    """Ritorna (titolo, artista, posizione_s, durata_s, playing) oppure None."""
    if manager is None:
        return None
    session = manager.get_current_session()
    if session is None:
        return None
    try:
        props = await session.try_get_media_properties_async()
        title = props.title or ""
        artist = props.artist or ""
        timeline = session.get_timeline_properties()
        playing = session.get_playback_info().playback_status == PlaybackStatus.PLAYING

        start = timeline.start_time.total_seconds()
        end = timeline.end_time.total_seconds()
        duration = max(0.0, end - start)
        position = timeline.position.total_seconds() - start

        if playing:
            try:  # la posizione e' quella dell'ultimo aggiornamento: aggiungi il tempo trascorso
                last = timeline.last_updated_time
                if last.tzinfo is None:
                    last = last.replace(tzinfo=timezone.utc)
                delta = (datetime.now(timezone.utc) - last).total_seconds()
                if 0 <= delta < 600:
                    position += delta
            except Exception:  # noqa: BLE001
                pass
        position = max(0.0, position)
        if duration > 0:
            position = min(position, duration)
        return title, artist, position, duration, playing
    except Exception:  # noqa: BLE001
        return None


# ------------------------------------------------------------------------ main
async def run_bridge(args):
    if SessionManager is None:
        sys.exit(
            "Mancano i moduli per leggere il brano da Windows:\n"
            "  pip install winrt-runtime winrt-Windows.Media.Control "
            "winrt-Windows.Foundation winrt-Windows.Foundation.Collections"
        )
    manager = await SessionManager.request_async()
    meter = None if args.no_level else LevelMeter(args.gain)
    media = MediaKeys()
    ser = None
    last_print = None
    next_status = 0.0
    print("Ponte attivo. Ctrl+C per fermare.")
    try:
        while True:
            if ser is None:
                ser = open_serial(args.port)
            now = time.monotonic()
            try:
                media.poll(ser, now)  # tasti multimediali richiesti dalla scheda
                if now >= next_status:
                    next_status = now + args.interval
                    info = await read_media(manager)
                    if info is None:
                        line = "STATUS|||0|0|0"
                        if meter is not None:
                            line += "|0"
                    else:
                        title, artist, pos, dur, playing = info
                        line = "STATUS|{}|{}|{}|{}|{}".format(
                            clean(title), clean(artist), int(pos), int(dur), 1 if playing else 0)
                        if meter is not None and meter.ok:
                            line += "|{}".format(meter.level if playing else 0)
                        shown = (title, artist, playing)
                        if shown != last_print:
                            last_print = shown
                            print(f"{'>' if playing else '||'} {artist} - {title}")
                    send_line(ser, line)
            except (serial.SerialException, OSError):
                print("Connessione persa, riprovo...")
                try:
                    ser.close()
                except Exception:  # noqa: BLE001
                    pass
                ser = None
            await asyncio.sleep(0.02)
    finally:
        if meter is not None:
            meter.stop()
        if ser is not None:
            ser.close()


def one_shot(args, command):
    ser = open_serial(args.port)
    send_line(ser, command)
    time.sleep(0.5)
    ser.close()
    print(f"Inviato: {command}")


def main():
    ap = argparse.ArgumentParser(description="Ponte PC -> scheda Concorso")
    ap.add_argument("--port", help="porta seriale, es. COM5 (default: rilevata da sola)")
    ap.add_argument("--list", action="store_true", help="elenca le porte seriali ed esce")
    ap.add_argument("--calibrate", action="store_true", help="avvia la calibrazione tasti/LED")
    ap.add_argument("--reset-calibration", action="store_true", help="ripristina la mappatura di default")
    ap.add_argument("--demo", choices=["on", "off"], help="canzone di prova sulla scheda")
    ap.add_argument("--no-level", action="store_true", help="non inviare il livello audio")
    ap.add_argument("--gain", type=float, default=1.6, help="guadagno del livello audio (default 1.6)")
    ap.add_argument("--interval", type=float, default=0.25, help="secondi tra gli invii (default 0.25)")
    args = ap.parse_args()

    if args.list:
        list_ports()
        return
    if args.calibrate:
        one_shot(args, "CAL|1")
        return
    if args.reset_calibration:
        one_shot(args, "CAL|0")
        return
    if args.demo:
        one_shot(args, "DEMO|1" if args.demo == "on" else "DEMO|0")
        return
    try:
        asyncio.run(run_bridge(args))
    except KeyboardInterrupt:
        print("\nFermato.")


if __name__ == "__main__":
    main()
