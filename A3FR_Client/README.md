# A3FR_Client (Arma 3 x64 Client Extension)

Extension native C++17 x64 pour **Arma 3 Fishers Reborn**, conçue dès l'origine pour la transparence et la validation **BattlEye**.

## Architecture & Sécurité BattlEye

- **Domaine HTTPS codé en dur** : `https://fishersreborn.fr` uniquement (`/uploads/...`, `/api/client-dll/...`).
- **Sandbox disque stricte** :
  - Cache local : `%LOCALAPPDATA%\A3FR_Client\cache\<subdir>\`
  - Screenshots Fishers Phone : `%USERPROFILE%\Documents\Arma 3\Screenshots\fphone_*.png`
- **Zéro API sensible** : aucun sous-processus (`CreateProcess`/`ShellExecute`), aucun hook GPU/DirectX, aucune lecture mémoire, aucun packer/obfuscateur.
- **Asynchrone non-bloquant** : file worker dédiée + callbacks Arma 3 `ExtensionCallback` découpés automatiquement en chunks de `8192` octets.

## Build (Windows x64 — MSVC + CMake)

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release
.\build\Release\a3fr_smoke_test.exe
```

## Vérification des imports PE (BattlEye)

```powershell
dumpbin /exports build\Release\A3FR_Client_x64.dll
dumpbin /imports build\Release\A3FR_Client_x64.dll
```

## Protocole SQF (`ExtensionCallback`)

Toutes les réponses asynchrones arrivent via `addMissionEventHandler ["ExtensionCallback", ...]` avec :
- `_name` = `"A3FR_Client"`
- `_function` = `"<reqId>|<kind>|<chunkIndex>|<totalChunks>"`
- `_data` = payload brut du chunk (réassemblé automatiquement par `A3PL_ClientDLL.sqf`).
