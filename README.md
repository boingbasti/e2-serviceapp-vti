# e2-serviceapp-vti

Cross-Build-Umgebung für das Enigma2-Plugin **ServiceApp** samt eigenem **exteplayer3**- und **FFmpeg**-Unterbau, angepasst für VTi-Images (VTi 15: VU+ Uno 4K SE, ARM armv7ahf; VU+ Solo2, MIPS mips32el. VTi 16: VU+ Duo 4K Lite, ARM armv7ahf). ServiceApp bindet Streams (z. B. Zattoo, HLS-Mediatheken) als eigenständige Wiedergabe-Engine in Enigma2 ein.

Dieses Repository enthält ausschließlich Quellcode, eigene Patches und Build-Skripte, **keine fertigen Binaries oder IPK-Pakete**.

## Herkunft & Quellen

- **serviceapp** (`serviceapp/`): Fork von [mx3L/serviceapp](https://github.com/mx3L/serviceapp), enthält zusätzlich Codeanteile aus OpenPLi-Enigma2.
- **exteplayer3** (`exteplayer3-build/src/`): Fork von [skyjet18/exteplayer3](https://github.com/skyjet18/exteplayer3).
- **FFmpeg** (Build-Rezept unter `exteplayer3-build/`, `mips/exteplayer3-build/`, `vti16/exteplayer3-build/`): [ffmpeg.org](https://ffmpeg.org/), Version 6.1.1 (VTi 15) bzw. 7.0.2 (VTi 16). Der FFmpeg-Quellcode selbst ist nicht Teil dieses Repositories.

Details zu Lizenzen und übernommenen/eigenen Anteilen je Komponente stehen in [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).

## Eigene Erweiterungen (Auswahl)

- ABI-Kompatibilitätsfixes für VTi-Enigma2 (VTable-Offsets, Event-Enums, glibc-Symbolversionen auf ARM und MIPS)
- Native HLS-Stream-Vorauswahl im FFmpeg-HLS-Demuxer, um bei Multi-Bitrate-/Multi-Audio-Streams unnötige Sub-Playlist-Downloads zu vermeiden (Details in [docs/hls_preselection_documentation.md](docs/hls_preselection_documentation.md))
- Robustere Bild/Ton-Synchronisation bei HLS-Streams: Cross-Track-AV-Delta-Cache hält Video und Audio auch nach Segment-/Ad-Splice-Wechseln oder längeren Netzwerk-Unterbrechungen synchron
- Diverse Absturz- und Speicherleck-Fixes (u. a. Reentrancy-Guard beim Streamwechsel, EPG-Cache-Absturzsicherheit)
- Optionales Debug-Logging (standardmäßig deaktiviert, um die RAM-Disk `/tmp` nicht vollzuschreiben)
- Automated Picon Sync für Stream-Bouquet-Einträge ohne eigenes Picon
- Wiedergabe-Fortsetzung (Resume) und Sprungmarken für lokale Dateien via `iCueSheet`
- Reale Laufzeit für lokale Dateien ohne Wiedergabe (`getLength()` per FFmpeg-Probe), für Movie-Wall-artige Drittanbieter-Plugins
- Optionaler PCM-Audio-Export für Drittanbieter-Plugins (z. B. Live-Untertitel per Spracherkennung) über eine feste Named Pipe, ohne zweite Verbindung zum Stream (Details in [docs/pcm_audio_export_documentation.md](docs/pcm_audio_export_documentation.md))
- Info-Key für Drittanbieter-Plugins, um zu erkennen, ob eine Wiedergabe gerade über ServiceApp (`exteplayer3`/`gstplayer`) oder über den nativen Player läuft
- Aufnahme von ServiceApp-Kanälen (Referenztyp 5001/5002): unabhängiger Hintergrundprozess statt Zugriff auf den laufenden Wiedergabepfad, dadurch auch als Timer-Aufnahme im Standby nutzbar; speichert `.ts`+`.meta`, bei EPG-Verknüpfung zusätzlich `.eit`
- MPEG-DASH-Unterstützung (`.mpd`) für Wiedergabe und Aufnahme, inklusive automatischer Bitraten-Auswahl mit Hardware-Decoder-Schutz (kein UHD-H.264 auf Boxen, die es nicht dekodieren können)
- Titel und Interpret bei Webradio (ICY-StreamTitle, ID3-Tags) in Infobar und Frontdisplay über die `iRdsDecoder`-Schnittstelle von Enigma2
- Tonspurwechsel bei Live-DASH-Streams mit mehreren Tonspuren ohne Bild-/Ton-Versatz, gleichnamige Spuren werden durchnummeriert
- Deutlich schnelleres Spulen in bestimmten, über HTTP abgespielten Streams/Dateien ohne Index (lineare Byte-Schätzung statt FFmpegs binärer Suche)
- MIPS-Portierung inkl. eigenständiger glibc-Kompatibilitätsschicht (siehe [mips/MIPS_HEISENBUG.md](mips/MIPS_HEISENBUG.md), [mips/MIPS_VOD_TIMER_BUG.md](mips/MIPS_VOD_TIMER_BUG.md))
- Direkte Wiedergabe von `.m2ts`/`.mts`-Dateien (z. B. komplette Blu-Ray-Rips) über exteplayer3, da der native Hardware-Decoder bestimmte DTS-HD-HRA-Tonspuren nicht decodieren kann
- TLS 1.3 und AVIF-Dekodierung im FFmpeg-Build für VTi 16, durch Linken gegen die nativen System-Libs des Images (OpenSSL 3.3.1, libdav1d) statt gegen veraltete Kompatibilitäts-Libs
- Forced-Untertitelspuren werden erkannt, im Menü entsprechend gekennzeichnet und können optional automatisch aktiviert werden (nur die Forced-Spur, nie der volle Dialog)
- Aufnahme von RTSP-/RTMP-Kamerastreams (z. B. IP-Kameras) über ServiceApp, inklusive Fix für eine fälschlich gemeldete „Festplatte voll?"-Meldung
- Dauerhaftes Standbild bei Live-HLS-Werbeübergängen (Server-Side Ad Insertion) behoben, deutlich robusterer Bild/Ton-Gleichlauf danach
- Mehrfache Bildparameter (SPS/PPS) aus dem avcC-Header werden jetzt alle übernommen, behebt Klötzchenbildung bei manchen Live-DASH-Diensten
- Optionale Startverzögerung bei Live-Streams, gegen Hardware-Decoder, die zu spät eintreffenden Ton dauerhaft verwerfen
- Weniger neue HTTP-Verbindungen bei DASH-Streams: Verbindungen bleiben offen, ein einmal gelernter CDN-Edge-Redirect wird direkt weiterverwendet
- Neue Einstellung: korrekter Sendername statt Sendungstitel bei IPTV-Sendern (5001/5002) mit EPG-Daten, optional aktivierbar
- Mehrere Stabilitätsfixes aus dem exteplayer3-Originalprojekt übernommen: Absturzschutz bei beschädigten H.264/H.265-Streams, Untertitel-Crash und -Speicherleck behoben, kein Zombie-Prozess mehr nach einem Enigma2-Absturz während der Wiedergabe
- DASH startet bei mehreren Tonspuren derselben Sprache jetzt automatisch mit der besseren (z. B. 5.1 statt Stereo), statt immer die erste Repräsentation im Manifest zu nehmen
- Videocodec und Audiokanäle über die Standard-Enigma2-Schnittstellen (`iServiceInformation`) abrufbar, für Drittanbieter-Plugins mit Mediainfo-Anzeige, inklusive echtem Quellcodec bei Software-Decode statt generischem „PCM"
- Erkennung externer Forced-Untertiteldateien anhand des Dateinamens (z. B. `Film.de.forced.srt`), wie sie Plex, Kodi und Bazarr anlegen
- Vor- und Zurückspulen mit `<<`/`>>` von Keyframe zu Keyframe
- Grafische Untertitel (PGS, DVB, XSUB), auch im Modus „Nur Forced"
- Kapitel aus MKV/MP4 als Sprungmarken, ohne die eigene `.cuts`-Datei zu verändern
- Beschreibung aus einer `.eit`-Datei neben lokalen Filmen in der Filmliste
- Optionale Echtzeit-Umwandlung von DTS/TrueHD in Dolby Digital (Plus) und HE-AAC in AAC-LC
- Dual-Mono-Tonspuren (links/rechts wählbar), Sprünge auf die Millisekunde, eingebettete Cover für Plugins und Skins
- HLG-HDR auf der VU+ Duo 4K Lite unter VTi 16
- Automatischer Neuaufbau abgebrochener Live-Streams, gemerkte Tonspur pro IPTV-Sender
- Verschlüsselte Streams per `#sapp_key=` für Wiedergabe und Aufnahme
- 5001/5002-Aufnahmen mit neuen Versuchen bei Verbindungsfehlern und eigener Fehlermeldung statt „Festplatte voll?"

Vollständige Liste aller Fixes mit technischem Hintergrund: [CHANGELOG.md](CHANGELOG.md).

## Voraussetzungen

- Linux-Build-Host (getestet unter Debian)
- Für ARM: Cross-Compiler `gcc-arm-linux-gnueabihf`/`g++-arm-linux-gnueabihf`, `patchelf`
- Für MIPS: Cross-Compiler `gcc-mipsel-linux-gnu`/`g++-mipsel-linux-gnu`
- Ein Sysroot der Zielbox (Header/Libraries von Enigma2 und Python 2.7), von einer laufenden Box bezogen. Ist nicht Teil dieses Repositories. Einige Enigma2-Header müssen dabei an das tatsächliche Speicherlayout der VTi-Binary angepasst werden. Sonst baut serviceapp zwar fehlerfrei, hängt oder stürzt aber auf der Box ab:
  - `lib/base/object.h`: `DECLARE_REF` enthält bei VTi nach dem Referenzzähler zusätzlich einen `pthread_mutex_t`. Ohne diesen Platzhalter liegen alle folgenden Felder verschoben.
  - `lib/base/smartptr.h`: `ePtr<T>` ist bei VTi 16 Byte groß, nach dem Zeiger folgt ein 12-Byte-Puffer `ptr_str`, den jeder Konstruktor und jede Zuweisung per `updatePtrString()` aktuell halten muss.
  - `lib/base/ebase.h`: `eTimer::nextActivation` ist auf VTi 15 ein eigener 4+4-Byte-Zeitwert (32-Bit `time_t`), auf VTi 16 das normale 64-Bit-`struct timespec`.
  - `lib/service/iservice.h`: Die Vtables müssen der VTi-Binary entsprechen. `iStaticServiceInformation` ohne die OpenPLi-Erweiterungen `getTransponderData`, `getFileSize` und `isCrypted`, `iServiceInformation` ohne `getTransponderData`, `getAITApplications`, `getCaIds` und `getFileSize`, `iPlayableService` ohne `tap()`, aber mit `setQpipMode()`, `iRecordableService` mit sechs zusätzlichen VTi-Methoden (u. a. `prepareDummyService`, `setMarker`, `setTransformedTimeshift`).
  - `lib/gdi/epng.h`: `loadPNG()` mit drei Parametern (ohne den vierten `cached`-Parameter).
  - `lib/dvb/subtitle.h`: Ein schlanker Header nur mit `eDVBSubtitleRegion` und `eDVBSubtitlePage` im VTi-Layout. Größe und Feldoffsets prüft `serviceapp.cpp` beim Kompilieren.

  Hintergrund zu den einzelnen Abweichungen steht im CHANGELOG im Abschnitt „Enigma2-ABI-Kompatibilität“.
- Ein `sigc++-1.2`-Build für die Ziel-Architektur (siehe [Dockerfile](Dockerfile) für ein Beispiel-Setup)

## Build-Anleitung

### ARM (armv7ahf-vfp-neon)

```bash
cd exteplayer3-build
./build-ffmpeg.sh          # FFmpeg-Shared-Libs + Binaries
./build.sh                 # exteplayer3 bauen & als IPK verpacken
./package-ffmpeg-ipk.sh    # FFmpeg-Binary verpacken
cd ..
./build-serviceapp.sh      # serviceapp.so bauen
./package-serviceapp-ipk.sh
```

Ergebnis liegt jeweils in `release/`.

### mips32el (VU+ Solo2)

Analoger Ablauf mit der MIPS-Toolchain, Skripte unter `mips/` bzw. `mips/exteplayer3-build/`:

```bash
cd mips/exteplayer3-build
./build-ffmpeg.sh
./build.sh
./package-ffmpeg-ipk.sh
cd ..
./build-serviceapp.sh
./package-serviceapp-ipk.sh
```

### VTi 16 (VU+ Duo 4K Lite, armv7ahf)

Eigener Unterbau (neuere glibc/libstdc++-ABI, FFmpeg 7.0.2 statt 6.1.1), Skripte unter `vti16/` bzw. `vti16/exteplayer3-build/`, greift für den gemeinsamen Quellcode und die Patches direkt auf `exteplayer3-build/` im Wurzelverzeichnis zurück:

```bash
cd vti16/exteplayer3-build
./build-ffmpeg.sh
./build.sh
./package-ffmpeg-ipk.sh
cd ..
./build-serviceapp.sh
./package-serviceapp-ipk.sh
```

## Lizenz

Eigener Code steht unter der [GNU General Public License v2.0](LICENSE), wie auch alle übernommenen Bestandteile. Details je Komponente in [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).
