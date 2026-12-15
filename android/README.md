# Compilar y probar en Android

En Windows se usaron PowerShell, MSVC con C++20, CMake 3.22.1, Ninja, JDK 17, Android SDK y Build Tools 35, Android NDK 26.3.11579264 y ADB. El objetivo de la app y del NDK es Android 10 (API 29), ABI `arm64-v8a`. CMake descarga las dependencias del proyecto y la base de firmas de Dolphin.

## Generar el proyecto nativo

Ejecuta desde la raíz del repositorio. Coloca una extracción propia de RMCE01 rev. 0 en `local/extracted/`, con `sys/`, `files/` y `tmd.bin`. La plantilla utiliza las direcciones de esa revisión. Para reproducir exactamente la exportación que se depuró, usa también el CSV privado de límites de función del REL reubicado y habilita `symbols_csv` en la copia local.

```powershell
cmake -S . -B build-host
cmake --build build-host --config Release --target nwiirecomp --parallel
Copy-Item android/rmce01.example.toml local/rmce01.toml
& build-host/nWiiRecomp/Release/nwiirecomp.exe local/rmce01.toml
```

El recompilador copia `nWiiRuntime` a la exportación. Si cambias el runtime, vuelve a exportar a un directorio nuevo o sincroniza los archivos que cambiaste antes de recompilar.

## Compilar y empaquetar

```powershell
$sdk = Join-Path $env:LOCALAPPDATA 'Android/Sdk'
$ndk = Join-Path $sdk 'ndk/26.3.11579264'
$cmake = Join-Path $sdk 'cmake/3.22.1/bin/cmake.exe'
$ninja = Join-Path $sdk 'cmake/3.22.1/bin/ninja.exe'
& $cmake -S export-rmce01-rel -B build-android-rel -G Ninja `
  "-DCMAKE_MAKE_PROGRAM=$ninja" `
  "-DCMAKE_TOOLCHAIN_FILE=$ndk/build/cmake/android.toolchain.cmake" `
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-29 `
  -DCMAKE_BUILD_TYPE=Release -DSDL_SHARED=ON
& $cmake --build build-android-rel --target MarioKartWiiRMCE01 --parallel
& android/package-debug.ps1 -BuildDirectory build-android-rel `
  -SdlSource build-android-rel/_deps/sdl2-src -SdkDirectory $sdk
```

El empaquetador firma y verifica `build-android-rel/rmce01-debug.apk`. La app abre los datos de la extracción en su directorio de archivos privado o en su directorio externo específico. Ejemplo para un solo dispositivo de prueba conectado por ADB.

```powershell
$adb = Join-Path $sdk 'platform-tools/adb.exe'
& $adb install -r build-android-rel/rmce01-debug.apk
& $adb shell 'mkdir -p /data/local/tmp/nwii-rmce01'
& $adb push local/extracted/sys local/extracted/files local/extracted/tmd.bin /data/local/tmp/nwii-rmce01/
& $adb shell 'run-as org.nwiirecomp.mkwii mkdir -p files/game'
& $adb shell 'run-as org.nwiirecomp.mkwii cp -R /data/local/tmp/nwii-rmce01/. files/game/'
& $adb shell 'am start -n org.nwiirecomp.mkwii/org.libsdl.app.SDLActivity'
```

Con varios dispositivos conectados, añade `-s SERIAL` a cada comando ADB. Para activar el registro de arranque, crea `files/diagnostics` con `run-as` antes de abrir la app. El registro queda en `files/boot.log`. Una primera línea con direcciones separadas por comas permite limitar la traza de llamadas.

## Instalar el juego en el dispositivo

La app instala el juego sola desde una imagen RVZ, como el instalador de Unleashed Recompiled:

1. Copia el `.rvz` de tu disco (Dolphin, compresión Zstandard) en `Android/data/org.nwiirecomp.mkwii/files/sources/` del dispositivo, por USB (MTP) o con `adb push`.
2. Abre la app. Extrae la partición del juego a su almacenamiento privado (`files/game`) con una pantalla de progreso y, al terminar bien, borra el `.rvz`.
3. Si falla, el `.rvz` se conserva y la pantalla muestra el motivo.

RVZ guarda los datos de la partición ya descifrados, así que no hace falta ninguna clave de la consola. Hace falta espacio para la imagen y el juego a la vez (unos 5,4 GB con RVZ de 2,8 GB); después quedan unos 2,6 GB.

Para probar la extracción en PC: `NWII_INSTALL_RVZ=<imagen.rvz> NWII_INSTALL_OUT=<carpeta> MarioKartWiiRMCE01.exe`.

## Mapa de entrada

Los mandos se emparejan en Android. El runtime usa el mapa de gamepad de SDL2.

| Acción | Xbox Series / One con Bluetooth | DualShock 4 / DualSense | Teclado y ratón |
|---|---|---|---|
| Girar | Palanca izquierda | Palanca izquierda | A/D o flechas izquierda/derecha |
| Acelerar o aceptar | A | Cruz | W, Espacio o clic izquierdo |
| Frenar o volver | B | Círculo | S o clic derecho |
| Derrapar | RB | R1 | Mayús izquierda |
| Usar objeto | LB | L1 | E o clic central |
| Pausa | Menú | Options | Enter o Esc |

Se comprobaron los eventos de teclado, ratón y mando virtual, incluida la desconexión. Quedan pendientes los mandos Bluetooth físicos en Android 10 y los controles durante una carrera.
