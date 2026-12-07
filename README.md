# SpaceX SmallTV-Ultra (Launch Countdown)

Alternatywny firmware dla ekranika **GeekMagic SmallTV-Ultra** (`ESP8266 / ESP-12F`, 4 MB Flash, wyświetlacz `240×240 ST7789 IPS`) zamieniający urządzenie w zegar odliczający do startów rakiet **SpaceX** oraz dowolnych innych agencji kosmicznych z bazy **Launch Library 2**.

## Najważniejsze funkcje

- **3 style ekranu (`240×240` bez migotania):**
  - *Mission Control* (ikona rakiety, kafelki `DNI / GODZ / MIN / SEK`, pasek postępu i kolejny start `KOLEJNY`),
  - *Orbital HUD* (pierścień postępu wokół zegara),
  - *Klasyczny czysty* (minimalistyczny układ z podglądem `NET` i sygnalizacją `NOWY TERMIN`).
- **18 rozpoznawanych modeli rakiet** rysowanych wektorowo w kodzie (`Falcon 9`, `Falcon Heavy`, `Starship`, `Dragon`, `Electron`, `Neutron`, `Ariane`, `Vega`, `Vulcan`, `Atlas`, `New Glenn`, `Sojuz`, `H3`, `Long March`, `PSLV`, `LVM3`, `Alpha` + `Uniwersalna`) oraz tryb **Auto akcent**.
- **Finałowe odliczanie `10..1 -> LIFTOFF!`:** duże cyfry w ostatnich 10 sekundach i zielony ekran `LIFTOFF!` przez `15 s` od `T-0` (z automatyczną pauzą pobierania w oknie `T-20 s .. T+15 s`).
- **Obsługa `net_precision`:** przy dalekich terminach (`M`, `Q1..Q4`, `DAY`, `Y`, itd.) pokazuje przybliżony termin (np. `LUTY 2027`, `Q4 2026`) z informacją `Godzina nieustalona`.
- **Wybór agencji z panelu WWW:** SpaceX (`#121`), Rocket Lab, ULA, Blue Origin, Arianespace lub wyszukiwarka wszystkich operatorów z katalogu Launch Library 2 (puste pole = wszystkie agencje).
- **Tryb dzień / noc:** automatyczne przyciemnianie wg godzin lokalnych (`CET/CEST`), z możliwością całkowitego wygaszenia (`0%`) w nocy.
- **Odporność na limity i brak sieci:**
  - adaptacyjny harmonogram odpytywania pod limit `15 zapytań/h` `ll.thespacedevs.com` (z obsługą `HTTP 429 Retry-After` oraz awaryjnym użyciem `lldev.thespacedevs.com` wyłącznie przy braku zapisanych danych),
  - pamięć cache w EEPROM (`LCH2`) + łagodny tryb offline po starcie bez routera.

---

## Wgrywanie przez Wi-Fi (OTA w 2 krokach)

Fabryczny układ partycji na GeekMagic często nie mieści bezpośrednio większego obrazu z TLS/TFT, dlatego pierwsza instalacja z oryginalnego oprogramowania idzie w **2 krokach**:

1. **Krok 1 (Loader):** w fabrycznym panelu GeekMagic wejdź w aktualizację firmware (`/update`) i wgraj plik:
   - `spacex-loader.bin`
   *(Po restarcie urządzenie uruchomi prosty serwer OTA na `/update`.)*
2. **Krok 2 (Właściwy firmware):** połącz się z siecią lub otwórz stronę `/update` zegara i wgraj:
   - `spacex-smalltv-ultra.bin`

> **Kolejne aktualizacje:** mając już wgrany nasz firmware, nowe wersje `spacex-smalltv-ultra.bin` wgrywasz bezpośrednio w panelu WWW przyciskiem **„Aktualizacja OTA (.bin)”** (`/update`) — krok 1 nie jest już potrzebny.

---

## Pierwsze uruchomienie i konfiguracja

1. Jeśli zegar nie zna jeszcze domowego Wi-Fi (lub stara sieć jest poza zasięgiem przez ok. `20 s`), uruchamia własny punkt dostępowy **`SpaceX-TV-Setup`**.
2. Połącz się telefonem/komputerem z `SpaceX-TV-Setup` i otwórz **`http://192.168.4.1`**.
3. Wybierz swoją sieć **Wi-Fi 2.4 GHz** i wpisz hasło.
4. Po połączeniu panel konfiguracji zegara jest dostępny pod jego adresem IP (widocznym na ekranie) lub pod **`http://spacex-tv.local`**.

---

## Kompilacja ze źródeł (PlatformIO)

Wymagany [PlatformIO](https://platformio.org/):

```bash
pio run
```

Plik wynikowy powstaje w `.pio/build/smalltv_ultra/firmware.bin`.  
Wszystkie parametry sprzętowe wyświetlacza (`ST7789 240×240`, piny SPI oraz `TFT_BL=5` active LOW) są zdefiniowane w `platformio.ini`.

---

## Źródło danych

Dane o startach dostarcza darmowe API [The Space Devs — Launch Library 2](https://thespacedevs.com/llapi).
