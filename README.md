<p align="center"><img src="docs/icon.png" width="128" alt="Icono de nWii Kart Installer"></p>

# nWii Kart Installer

## ⬇️ Descargar / Download

### **[📦 Descargar nWii Kart Installer (APK, ~87 MB)](https://github.com/enriquefloreslopez/nwii-kart-installer/releases/latest/download/nWiiKartInstaller.apk)**

Todas las versiones / All releases: https://github.com/enriquefloreslopez/nwii-kart-installer/releases

### Formato del respaldo del juego / Game backup format

Necesitas **tu propio respaldo** de *Mario Kart Wii* **de EE. UU. (ID `RMCE01`)**, en uno de estos formatos:

| Formato | Qué poner en la carpeta |
|---|---|
| **`.rvz`** (recomendado) | Solo el archivo `.rvz` (creado con Dolphin a partir de tu disco) |
| **`.iso`** | El `.iso` **y** tu `keys.bin` (sacado de tu consola con BootMii) |

No sirven `.wbfs`, `.wia`, `.gcz` ni `.ciso` (conviértelos a `.rvz` con Dolphin). La app comprueba el juego antes de instalar.

You need **your own backup** of the **USA** version (ID `RMCE01`): a **`.rvz`** file (recommended), or an **`.iso` plus your console's `keys.bin`** (BootMii). `.wbfs`, `.wia`, `.gcz` and `.ciso` are not supported: convert them to `.rvz` with Dolphin.

### Instalación rápida / Quick install

1. Descarga e instala el APK de arriba (permite "instalar apps desconocidas" si Android lo pide).
2. Copia tu `.rvz` (o `.iso` + `keys.bin`) a **`Memoria interna/Download/nWiiKart`**.
3. Abre **nWii Kart Installer**, acepta el permiso de archivos y toca **Buscar**: tu juego debe salir como **✓ Válido**.
4. Conecta el cargador, toca **Instalar** y deja la app abierta (~2 h; la pantalla se mantiene encendida sola).
5. Al terminar, se borra la imagen del disco y el juego arranca. Desde entonces, abrir la app abre el juego directamente.

1. Download and install the APK above. 2. Copy your `.rvz` (or `.iso` + `keys.bin`) to **`Internal storage/Download/nWiiKart`**. 3. Open the app, allow file access, tap **Buscar** (Search): the game must show **✓ Válido**. 4. Plug in the charger, tap **Instalar** (Install) and keep the app open (~2 h). 5. The disc image is deleted at the end and the game starts; from then on the app opens the game directly.

Requisitos / Requirements: Android 10+, ARM64, ~6 GB libres durante la instalación / free during install (queda ~2.8 GB / ~2.8 GB at the end).

---

**[Español](#español) · [English](#english)**

---

## Español

### ¿Qué es nWii Kart Installer?

**nWii Kart Installer** es una aplicación gratuita y de código abierto para Android que convierte una copia de seguridad de un juego de Wii que **ya posees** en una app que funciona de forma nativa en tu tableta o teléfono Android.

No es un emulador tradicional. Utiliza **recompilación estática**: la aplicación lee el programa del juego desde **tu propia copia del disco** (`.rvz`, o `.iso` + `keys.bin` extraído de tu consola) y lo traduce, **en tu propio dispositivo**, a código que el procesador de Android ejecuta directamente.

> **Importante: esta app NO incluye ningún juego.** Necesitas tu propia copia del disco y, si corresponde, tus propias claves (`keys.bin`) extraídas de tu consola. Sin ellas, la app no puede hacer nada.

**Resumen rápido:**
1. 💿 Prepara tu copia (`.rvz`, o `.iso` + `keys.bin`) y colócala en la carpeta **`Download/nWiiKart`**.
2. 📱 Instala la app (`.apk`, ~87 MB).
3. 📂 Abre la app y usa **Abrir carpeta** para verificar `Download/nWiiKart`.
4. 🔍 Toca **Buscar**, luego **Instalar**.
5. ⚡ Con el cargador conectado y la pantalla encendida: espera ~2 h → ¡a jugar!

---

### Aviso legal

- **Debes ser el propietario del juego original** y hacer tú mismo la copia (el "volcado") de **tu propio disco**. No descargues juegos de Internet: eso es piratería y no tiene soporte.
- Las claves `keys.bin` deben extraerse de **tu propia consola**; nunca uses claves de terceros.
- Esta app **no distribuye código, datos, gráficos, sonidos ni claves de Nintendo**. Todo lo necesario para jugar proviene de tu propia copia del disco.
- Este proyecto **no está afiliado, patrocinado ni aprobado por Nintendo**. Wii y Mario Kart son marcas de Nintendo; se mencionan solo para indicar compatibilidad.
- El software se ofrece "tal cual", sin garantía. Lo usas bajo tu propia responsabilidad.

---

### ¿Qué necesito?

| | |
|---|---|
| **Sistema** | Android 10 o más reciente |
| **Procesador** | ARM de 64 bits (ARM64 / arm64-v8a). Casi todos los teléfonos y tabletas desde 2017 lo son. **No funciona** en dispositivos Intel/AMD (x86), como algunos Chromebooks. |
| **Memoria (RAM)** | 3 GB o más recomendados |
| **Espacio libre** | Alrededor de **6 GB libres** durante la instalación (quedan unos **2.8 GB** al terminar). |
| **Tiempo** | La instalación tarda unas **2 horas** con la pantalla encendida. Con la pantalla apagada es unas **4 veces más lento** (~8 h). |
| **Cargador** | Se recomienda mantener el dispositivo conectado al cargador durante la instalación. |
| **Juego compatible** | La app te indicará qué copias son compatibles al tocar **Buscar**. |
| **Copia del juego** | `.rvz`, o bien `.iso` + `keys.bin` (extraído de tu propia consola). |

¿No sabes si tu equipo es ARM64 o qué versión de Android tiene? Mira en **Ajustes → Acerca del teléfono**. Una app gratuita como *CPU-Z* muestra la arquitectura en "Arquitectura" o "Conjunto de instrucciones".

---

### Paso a paso

#### Paso 1. Prepara tu copia del juego

Necesitas uno de los siguientes:

*   Un archivo **`.rvz`** de tu disco, o
*   Un archivo **`.iso`** junto con su **`keys.bin`** extraído de tu propia consola.

Si usas `.iso` + `keys.bin`, asegúrate de que ambos archivos estén juntos.

1. Obtén la copia de **tu propio disco** siguiendo guías de la comunidad para tu consola (Wii o Wii U con Homebrew Channel, por ejemplo).
2. Si tienes un `.iso`, puedes convertirlo a `.rvz` en una PC con Dolphin (versión de desarrollo/beta): clic derecho sobre el juego → **Convertir archivo…** → **RVZ**.
3. Copia el archivo `.rvz` (o el `.iso` + `keys.bin`) a la carpeta:

```
/storage/emulated/0/Download/nWiiKart
```

Es decir, la carpeta **`Download/nWiiKart`** del almacenamiento interno de tu tablet o teléfono.

> Puedes usar una computadora por USB, una memoria USB-OTG, una tarjeta SD o la nube para pasar el archivo al dispositivo.

#### Paso 2. Instala la aplicación

1. En el dispositivo, abre la página de **Releases** de este proyecto: https://github.com/enriquefloreslopez/nwii-kart-installer/releases.
2. Baja hasta la sección **Assets** de la versión más reciente y toca el archivo que termine en **`.apk`** (no los que dicen "Source code"). El APK pesa aproximadamente **87 MB**.
3. Ábrelo. Android te pedirá permiso para "instalar apps de origen desconocido": acéptalo **solo para tu navegador o gestor de archivos**.
4. Toca **Instalar**.

Si al tocar el `.apk` no pasa nada: ve a **Ajustes → Apps → Acceso especial → Instalar apps desconocidas**, elige tu navegador o gestor de archivos y activa **Permitir desde esta fuente**.

#### Paso 3. Coloca el archivo en la carpeta de la app

1. Abre la app una vez.
2. En pantalla verás la ruta exacta. También puedes tocar el botón **Abrir carpeta** para abrir directamente **`Download/nWiiKart`**.
3. Copia o mueve ahí tu archivo `.rvz` (o `.iso` + `keys.bin`).
4. Deja **solo un juego** en esa carpeta.

#### Paso 4. Busca el juego

Vuelve a la app y toca **Buscar**. La app revisa el archivo y te muestra lo que encontró:

- ✅ El archivo aparece como válido (con el resumen "1 válida(s) de 1 imagen(es)") → sigue al paso 5.
- ❌ Si indica que no es compatible o no lo encuentra, revisa la sección [Solución de problemas](#solución-de-problemas).

#### Paso 5. Instala el juego

1. **Conecta el cargador.**
2. Toca **Instalar**.
3. **Deja la app abierta en primer plano**: mantiene la pantalla encendida sola mientras instala.
4. Verás una barra de progreso con la etapa actual y el tiempo estimado.
5. Tarda unas **2 horas**. Es normal que el dispositivo se caliente un poco.

> Con la pantalla apagada la instalación es unas **4 veces más lenta** (~8 h).

¿Se interrumpió (llamada, se apagó la pantalla, se cerró la app)? **No pasa nada:** vuelve a abrir la app y toca **Instalar** otra vez. **Continúa donde se quedó**, no empieza de cero.

#### Paso 6. ¡A jugar!

Cuando termine:

- La app **borra automáticamente la imagen del disco y los archivos temporales** para liberar espacio.
- El juego **se abre directamente**.
- Las próximas veces, ábrelo tocando el icono de la app.

---

### Controles

- **Pantalla táctil:** botones en pantalla para acelerar, frenar, derrapar y usar objetos.
- **Mandos de Xbox y otros mandos Bluetooth:** empáralos en **Ajustes → Bluetooth** y abre la app. Funcionan como un mando de GameCube.
- **2 jugadores:** conecta dos mandos antes de abrir el juego y elige el modo para 2 jugadores en el menú. La pantalla se divide en dos.

---

### Solución de problemas

**"No hay espacio suficiente"**
Necesitas alrededor de **6 GB libres** durante la instalación. Borra fotos, videos o apps que no uses. Revisa en **Ajustes → Almacenamiento**.

**"La app no encuentra el archivo"**
- ¿Está el archivo en **`Download/nWiiKart`**?
- ¿Terminó de copiarse? Un archivo a medio copiar no sirve.
- ¿Es `.rvz`, o bien `.iso` + `keys.bin` juntos?
- ¿Hay solo un juego en la carpeta?

**"Región o versión no compatible"**
La app te dirá al tocar **Buscar** si tu copia es compatible. Solo las versiones soportadas se pueden instalar.

**"La instalación se interrumpió"**
Abre la app y toca **Instalar**: continúa desde donde se quedó. Mantén el cargador conectado, la pantalla encendida y otras apps cerradas.

**"El dispositivo se calienta mucho"**
Es normal que se entibie. Quítale la funda, ponlo sobre una superficie dura y fresca (no sobre la cama) y lejos del sol. Si lo pausas, la instalación continúa después.

**"La app se cierra al jugar"**
Cierra las demás apps. En dispositivos con menos de 3 GB de RAM el juego puede cerrarse por falta de memoria.

**¿Se borra mi progreso al actualizar la app?**
No: al instalar una versión nueva encima, tus partidas se conservan. Pero si desinstalas la app, Android borra todo (juego instalado y partidas) y tendrás que volver a instalar desde tu copia del disco.

**¿Puedo borrar la carpeta `Download/nWiiKart` después?**
Sí. La app ya borra la imagen y los temporales al terminar. La carpeta vacía no ocupa espacio.

---

### Compilar desde el código fuente (avanzado)

Para desarrolladores. Se necesita CMake 3.22+, Ninja, el Android NDK (o toolchain de Termux) y Python 3.

```sh
git clone <URL-DEL-REPOSITORIO>
cd nwiirecomp-android
cmake -S . -B build-host && cmake --build build-host --target nwiirecomp
# APK: ver android/README.md (empaquetado con android/package-debug.ps1)
```

Los detalles están en [`android/README.md`](android/README.md). El repositorio no contiene ni genera nada del juego sin tu propia copia del disco.

---

### Créditos y licencias

- **NWiiRecomp** (recompilador y runtime original): Copyright (c) 2026 Volodymyr Vovchok (BlackLine Interactive). Este proyecto es una obra derivada bajo la misma licencia ([`LICENSE`](LICENSE)).
- **Port a Android e instalador:** enriquefloreslopez.

Este proyecto utiliza software de terceros, cada uno con su propia licencia:

| Componente | Uso | Licencia |
|---|---|---|
| astc-encoder | Compresión de texturas en el dispositivo | Apache-2.0 |
| stb | Utilidades varias (imágenes, etc.) | MIT / Public Domain |
| Roboto | Fuente tipográfica | Apache-2.0 |
| LLVM / Termux toolchain | Compilador dentro del dispositivo | Apache-2.0 WITH LLVM-exception |
| libiconv | Dependencia del compilador | LGPL-2.1-or-later |
| SDL 2 | Ventana, audio, mandos | zlib |
| Zstandard (zstd) | Lectura de archivos RVZ | BSD-3-Clause |
| toml++ | Lectura de configuración | MIT |
| Android NDK sysroot | Cabeceras y bibliotecas del sistema | Apache-2.0 / BSD / NCSA |
| libxml2, libffi, ncurses, zlib, liblzma, libandroid-glob | Dependencias del compilador | MIT / estilo X11 / Zlib / 0BSD / BSD-3-Clause |

*(Cada componente incluye su texto de licencia correspondiente en la app o en el repositorio.)*

**Licencia de nuestro código:** licencia propia "MIT modificada con restricciones comerciales" (ver [`LICENSE`](LICENSE)). En resumen: puedes usarlo, copiarlo, modificarlo y compartirlo **gratis y sin fines comerciales**, citando al autor original. **No se permite el uso comercial** (venta, suscripciones, anuncios) sin un acuerdo escrito, ni usar el código para entrenar modelos de IA. El texto de `LICENSE` es el que vale.

---

## English

### What is nWii Kart Installer?

**nWii Kart Installer** is a free and open-source application for Android that turns a backup copy of a Wii game **you already own** into an app that runs natively on your Android tablet or phone.

It is not a traditional emulator. It uses **static recompilation**: the app reads the game's program from **your own disc copy** (`.rvz`, or `.iso` + `keys.bin` extracted from your console) and translates it, **on your own device**, into code that the Android processor executes directly.

> **Important: this app does NOT include any game.** You need your own disc copy and, if applicable, your own `keys.bin` extracted from your console. Without them, the app cannot do anything.

**Quick summary:**
1. 💿 Prepare your copy (`.rvz`, or `.iso` + `keys.bin`) and place it in the **`Download/nWiiKart`** folder.
2. 📱 Install the app (`.apk`, ~87 MB).
3. 📂 Open the app and use **Open folder** to verify `Download/nWiiKart`.
4. 🔍 Tap **Search**, then **Install**.
5. ⚡ With the charger connected and the screen on: wait ~2 h → play!

---

### Legal notice

- **You must own the original game** and make the copy ("dump") of **your own disc** yourself. Do not download games from the Internet: that is piracy and is not supported.
- The `keys.bin` must be extracted from **your own console**; never use third-party keys.
- This app **ships no Nintendo code, data, graphics, sounds or keys**. Everything needed to play comes from your own disc copy.
- This project is **not affiliated with, sponsored or endorsed by Nintendo**. Wii and Mario Kart are trademarks of Nintendo, mentioned only to state compatibility.
- The software is provided "as is", without warranty. Use it at your own risk.

---

### Requirements

| | |
|---|---|
| **System** | Android 10 or newer |
| **Processor** | 64-bit ARM (ARM64 / arm64-v8a). Almost every phone and tablet since 2017. **Not** Intel/AMD (x86) devices such as some Chromebooks. |
| **Memory (RAM)** | 3 GB or more recommended |
| **Free storage** | Around **6 GB free** during installation (about **2.8 GB** remain when finished). |
| **Time** | Installation takes about **2 hours** with the screen on. With the screen off it is about **4 times slower** (~8 h). |
| **Charger** | Keep the device plugged in during installation. |
| **Supported game** | The app will indicate which copies are compatible when you tap **Search**. |
| **Game copy** | `.rvz`, or `.iso` + `keys.bin` (extracted from your own console). |

Not sure about your Android version or processor? Check **Settings → About phone**; a free app like *CPU-Z* shows the "Architecture"/"Instruction set".

---

### Step-by-step installation

#### Step 1. Prepare your game copy

You need one of the following:

*   An **`.rvz`** file of your disc, or
*   An **`.iso`** file together with its **`keys.bin`** extracted from your own console.

If using `.iso` + `keys.bin`, make sure both files are together.

1. Obtain the copy of **your own disc** following community guides for your console (Wii or Wii U with Homebrew Channel, for example).
2. If you have an `.iso`, you can convert it to `.rvz` on a PC with Dolphin (development/beta build): right-click the game → **Convert File…** → **RVZ**.
3. Copy the `.rvz` file (or the `.iso` + `keys.bin`) to:

```
/storage/emulated/0/Download/nWiiKart
```

That is, the **`Download/nWiiKart`** folder in your tablet or phone's internal storage.

> You can transfer the file via USB from a computer, USB-OTG drive, SD card, or cloud storage.

#### Step 2. Install the app

1. On the device, open this project's **Releases** page: https://github.com/enriquefloreslopez/nwii-kart-installer/releases.
2. Scroll to **Assets** of the latest release and tap the file ending in **`.apk`** (not "Source code"). The APK is approximately **87 MB**.
3. Open it. Android will ask to allow "install unknown apps": allow it **only for your browser or file manager**.
4. Tap **Install**.

If nothing happens: **Settings → Apps → Special access → Install unknown apps** → your browser/file manager → **Allow from this source**.

#### Step 3. Place the file in the app's folder

1. Open the app once.
2. The screen will show the exact path. You can also tap the **Open folder** button to open **`Download/nWiiKart`** directly.
3. Copy or move your `.rvz` (or `.iso` + `keys.bin`) there.
4. Keep **only one game** in that folder.

#### Step 4. Find the game

Back in the app, tap **Search**. The app checks the file and shows what it found:

- ✅ **"Game detected"** → go to step 5.
- ❌ Anything else → see [Troubleshooting](#troubleshooting).

#### Step 5. Install the game

1. **Plug in the charger.**
2. Tap **Install**.
3. **Keep the app open in the foreground**: it keeps the screen on by itself while installing.
4. A progress bar shows the current stage and estimated time.
5. It takes about **2 hours**. The device getting warm is normal.

> With the screen off, installation is about **4 times slower** (~8 h).

Interrupted (call, screen off, app closed)? **No problem:** reopen the app and tap **Install** again. It **resumes where it stopped**.

#### Step 6. Play!

When it finishes:

- The app **automatically deletes the disc image and temporary files** to free space.
- The game **starts by itself**.
- Next time, just tap the app icon.

---

### Controls

- **Touch screen:** on-screen buttons to accelerate, brake, drift and use items.
- **Xbox and other Bluetooth controllers:** pair in **Settings → Bluetooth**, then open the app. It acts as a GameCube controller.
- **2 players:** connect **two controllers** before starting and pick 2-player mode in the menu. The screen splits in two.

---

### Troubleshooting

**"Not enough space"** — You need around **6 GB free** during installation. Delete unused photos, videos or apps.

**"The app can't find the file"** — Is the file in **`Download/nWiiKart`**? Did the copy finish? Is it `.rvz`, or `.iso` + `keys.bin` together? Is there only one game in the folder?

**"Unsupported region or version"** — The app will tell you when you tap **Search** if your copy is compatible.

**"Installation was interrupted"** — Open the app and tap **Install**: it resumes. Keep the device charging, screen on, other apps closed.

**"The device gets very hot"** — Some warmth is normal. Remove the case, place it on a hard, cool surface (not a bed), away from sunlight. If you pause, the installation resumes later.

**"The app closes while playing"** — Close other apps. Devices with less than 3 GB of RAM may run out of memory.

**Will updating the app erase my progress?** — No, installing a new version on top keeps your saves. **Uninstalling** erases everything (game and saves).

**Can I delete the `Download/nWiiKart` folder afterward?** — Yes. The app already deletes the image and temp files at the end. The empty folder takes no space.

---

### Building from source (advanced)

For developers: CMake 3.22+, Ninja, Android NDK (or Termux toolchain) and Python 3.

```sh
git clone <REPOSITORY-URL>
cd nwiirecomp-android
cmake -S . -B build-host && cmake --build build-host --target nwiirecomp
# APK: see android/README.md (packaged with android/package-debug.ps1)
```

Details are in [`android/README.md`](android/README.md). The repository contains and produces nothing from the game without your own disc copy.

---

### Credits and licences

- **NWiiRecomp** (original recompiler and runtime): Copyright (c) 2026 Volodymyr Vovchok (BlackLine Interactive). This project is a derivative work under the same licence ([`LICENSE`](LICENSE)).
- **Android port and installer:** enriquefloreslopez.

This project uses third-party components, each with its own licence:

| Component | Use | Licence |
|---|---|---|
| astc-encoder | Texture compression on the device | Apache-2.0 |
| stb | Various utilities (images, etc.) | MIT / Public Domain |
| Roboto | Typeface | Apache-2.0 |
| LLVM / Termux toolchain | On-device compiler | Apache-2.0 WITH LLVM-exception |
| libiconv | Compiler dependency | LGPL-2.1-or-later |
| SDL 2 | Window, audio, controllers | zlib |
| Zstandard (zstd) | RVZ file reading | BSD-3-Clause |
| toml++ | Configuration reading | MIT |
| Android NDK sysroot | System headers and libraries | Apache-2.0 / BSD / NCSA |
| libxml2, libffi, ncurses, zlib, liblzma, libandroid-glob | Compiler dependencies | MIT / X11-style / Zlib / 0BSD / BSD-3-Clause |

*(Each component includes its corresponding licence text in the app or repository.)*

**Licence of our code:** a custom "Modified MIT with Commercial Restrictions" licence (see [`LICENSE`](LICENSE)): free for personal, educational and non-commercial use with attribution to the original author; **no commercial use** without a written agreement; no use for AI training. The `LICENSE` text is authoritative.
[nvidia/nemotron-3.5-super-vl:free thread=pubreadme tokens in=6717 out=8897]

