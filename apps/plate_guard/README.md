# Plate Guard (`plate_guard`)

Natywna aplikacja dla BMW iDrive 7 (MGU) do lokalnego (100% offline) rozpoznawania tablic rejestracyjnych (ALPR/OCR) z przedniej i tylnej kamery auta oraz porownywania ich z lokalna baza pojazdow w formacie `plates.tsv`.

## Etapy wdrozenia
- **Etap 0**: szkielet aplikacji HMI (`1600x520`), autostart i logika w tle (`impl.background`), testowa baza startowa (`data/plate_guard/plates.tsv` -> `seed/`), silnik normalizacji i fuzzy matchingu polskich tablic (`plate_matcher.js`) wraz z testami.
- **Etap 1**: natywny daemon C++ (`plate-guard-daemon`, kompilowany w GitHub Actions na `ubuntu:18.04` / `glibc 2.27`) odbierajacy strumien kamer przez AVB + Intel Media SDK (`libmfxhw64`) z ustepowaniem fabrycznym widokom PDC / 360 oraz trybem diagnostycznym (zrzut klatek + logowanie dokladnej rozdzielczosci, FPS i tagow SEI).
- **Etap 2**: lekki potok ALPR/OCR w C++ pod europejskie/polskie tablice.
- **Etap 3**: alerty dzwiekowe MGU (`OapGenericOverlay`) i pelna integracja w tle.
- **Etap 4**: opcjonalne pobieranie wlasnego pliku `plates.tsv` po Wi-Fi oraz nakladka overlay nad CarPlay.

## Wlasna lokalna baza tablic (`plates.tsv`)
Mozesz edytowac `data/plate_guard/plates.tsv` (np. wpisac wlasne tablice testowe w slotach `WX1001T`, `KR2002T`, `GD3003T`) i odswiezyc wbudowany seed:
```sh
python3 kit/tools/import_plates.py data/plate_guard/plates.tsv
```
W aucie aplikacja sprawdza najpierw plik `plates.tsv` w swoim katalogu danych (`dataDir`), a w przypadku jego braku korzysta z wbudowanego `seed.pack`.

## Walidacja podgladu (Mac)
```sh
/Library/Frameworks/Python.framework/Versions/3.13/bin/python3 kit/tools/build.py plate_guard --preview-only
```
