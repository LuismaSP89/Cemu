# Notas de este fork (LuismaSP89/Cemu)

Este fork contiene tres cambios funcionales respecto a `cemu-project/Cemu`:

1. **Fix: luces/lens flares que atraviesan paredes en ZombiU** (issue upstream
   [cemu-project/Cemu#635](https://github.com/cemu-project/Cemu/issues/635), PR #2047).
2. **Fix: ZombiU no arranca con la actualización v32 (pantalla negra)** — `src/Cafe/Filesystem/fsc.cpp`:
   el listado de un directorio combinado base+update se ordena por nombre, como en consola; antes Cemu
   listaba primero los ficheros de la actualización y el juego indexaba mal sus archivos `.bfz`
   (PR upstream #2048, rama `fix/fsc-merged-dir-order`).
3. **Optimización del fix 1: publicar resultados de queries en el bucle idle del hilo GPU** —
   `src/Cafe/HW/Latte/Core/LatteCommandProcessor.cpp` (`LatteCP_readU32Deprc`). Cemu solo escribía en
   memoria los resultados de las occlusion queries terminadas en el vsync virtual o cada 8 `GX2QueryBegin`,
   así que aunque la GPU ya hubiese terminado el juego veía "no listo" y el fix 1 forzaba la sincronización
   completa casi en cada sondeo. Ahora el hilo GPU también los publica cuando se queda sin comandos (1 de cada
   8 iteraciones del bucle idle, porque la comprobación sondea fences de Vulkan), y la sincronización forzada
   queda como fallback poco frecuente. Idea tomada de
   [noeldvictor/Cemu-thor-experiment@3a61e0d](https://github.com/noeldvictor/Cemu-thor-experiment/commit/3a61e0d5dc23ad860efe5d337a447e76c86b0332);
   NO se adoptó la otra parte de ese commit (sustituir `_SyncForPendingQueryResult()` por `GX2DrawDone()`)
   porque `GX2DrawDone` solo emite `IT_HLE_SYNC_ASYNC_OPERATIONS` en Vulkan o con la opción "full sync",
   y en OpenGL/Metal dejaría de garantizar el resultado. Incluido en el PR #2047 como segundo commit
   (rama `fix/cpu-occlusion-query-sync`).

## Qué cambia y por qué

Archivo: `src/Cafe/OS/libs/gx2/GX2_Query.cpp`

ZombiU (motor LyN de Ubisoft) comprueba si cada luz está tapada dibujando un quad
invisible en su posición dentro de una **occlusion query de GX2 de tipo CPU**, y
lee el resultado con `GX2QueryGetOcclusionResult` **pocos milisegundos después,
en el mismo frame**. Si el resultado es 0 muestras apaga el destello; si hay
muestras, o si el resultado *aún no está listo*, lo dibuja a plena intensidad.

En la consola funciona porque el juego espera a la GPU al final de cada frame
(`GX2WaitTimeStamp`), así que la GPU nunca va retrasada y el resultado ya está
escrito cuando el juego pregunta. En Cemu el hilo de GPU va por detrás del hilo
PPC y el ~94% de las consultas devolvían "no listo" → destello siempre visible.

El fix: en `GX2QueryGetOcclusionResult`, si la query CPU sigue pendiente, se
emite el paquete `IT_HLE_SYNC_ASYNC_OPERATIONS`, se hace flush y se espera a que
la GPU retire el trabajo (lo mismo que hace `GX2DrawDone` con sincronización
completa) y se vuelve a comprobar. Solo paga el coste quien realmente sondea una
query pendiente (~1,6 sincronizaciones/frame en ZombiU, sin pérdida de FPS).

**Descartado durante la investigación** (no repetir): depth bounds test (el juego
no lo usa), render condicional (el juego no lo importa), problemas de ritmo de
presentación/VSync/DWM, y una primera versión del fix que devolvía el resultado
del frame anterior (rompía el motion blur del juego: copias múltiples de los
objetos al mover la cámara, porque otro sistema del juego también consume esas
queries y espera el resultado del frame actual).

## Ramas

- `main`: upstream `main` + el fix + este fichero + `workflow_dispatch` en
  `.github/workflows/build_check.yml` (solo para poder lanzar builds a mano en
  el fork).
- `fix/cpu-occlusion-query-sync`: los dos commits del fix de luces (sync + drenaje idle), rama del PR #2047.
- `fix/fsc-merged-dir-order`: solo el commit del fix de la actualización v32 (rama del PR #2048).

## Cómo actualizar el fork con el Cemu más reciente (rebase)

Requisitos: `git` y `gh` (GitHub CLI) autenticado como LuismaSP89. Sin toolchain
local: las builds se hacen en GitHub Actions.

```bash
git clone https://github.com/LuismaSP89/Cemu.git
cd Cemu
git remote add upstream https://github.com/cemu-project/Cemu.git
git fetch upstream

# 1) Ramas de los fixes (para los PR): rebase de cada commit sobre upstream/main
for b in fix/cpu-occlusion-query-sync fix/fsc-merged-dir-order; do
  git checkout $b && git rebase upstream/main && git push --force-with-lease origin $b
done

# 2) main del fork: reconstruir = upstream/main + fix + commits propios del fork
git checkout main
git rebase upstream/main
git push --force-with-lease origin main

# 3) Compilar en Actions (Windows x64) y descargar el ejecutable
gh workflow run "Build check" -R LuismaSP89/Cemu --ref main
gh run list -R LuismaSP89/Cemu --limit 1          # anotar el ID cuando termine (~40 min)
gh run download <RUN_ID> -R LuismaSP89/Cemu -n cemu-bin-windows-x64 -D out
# out/Cemu.exe -> copiar sobre el Cemu.exe de la instalación (comparte settings/mlc01/caches)
```

Si el rebase da conflicto, lo normal es que sea en `GX2_Query.cpp` porque upstream
haya tocado `GX2QueryGetOcclusionResult`: conservar la comprobación de pendiente
+ `_SyncForPendingQueryResult()` + re-comprobación antes de devolver `GX2_FALSE`.
Si upstream ya integró el PR, este fork deja de ser necesario: basta usar la
release oficial.

## Cómo verificar el fix

Cargar ZombiU, ponerse frente a una pared con una lámpara/fluorescente detrás:
el halo no debe verse a través de la pared, ni quieto ni moviéndose, y al
asomarse aparece con un fundido corto. Los FPS deben mantenerse en 30.

## Rama `wiimote-bt-passthrough` (10-nov-2026)

Port del soporte de Wii Remote de [GamesExObscura/CemuX](https://github.com/GamesExObscura/CemuX)
(MPL-2.0, mismo licenciamiento que Cemu): Wii Remote/MotionPlus/Nunchuk con hotplug, asignación
automática, batería, altavoz y **Bluetooth passthrough con un adaptador USB dedicado (WinUSB)**.
Guía de uso y lista de ficheros en `docs/WIIMOTE-BLUETOOTH-PASSTHROUGH.md`.

Cómo se hizo: CemuX es un único commit squash sin historia; su base de upstream está entre
`ad73c1e0` (15-may-2026) y `dbec2c71` (13-jun-2026). Se generó el diff base→CemuX solo de los
ficheros de la función (normalizado a LF) y se aplicó con `git apply -3` sobre `main`; conflictos en
`padscore.cpp` (CafeStaticVar de upstream) y en `WiimoteControllerProvider.*` (arranque perezoso de
hilos de upstream 52881127, que se conserva). Se quitaron a mano las dependencias de CemuX que no
vienen al caso (HomeSession/procesos HOME, guitarra virtual, CompatibilityDiagnostics/autotest).
No se tocaron VPAD, SDL ni DSU.

Para integrarla en `main`: `git merge wiimote-bt-passthrough`. Al sincronizar con upstream, los
conflictos esperables están en `WiimoteControllerProvider.cpp`, `padscore.cpp` e `InputManager.cpp`.

Ojo al sincronizar: un merge limpio no basta. Upstream renombró `SUPPORTS_WIIMOTE` a `HAS_WIIMOTE`
(8566e2aad) y dos bloques del port quedaron compilados en vacío sin ningún aviso. Tras cada sync,
buscar en `src/input` y `src/gui/wxgui/input` los nombres que upstream haya cambiado.

## Orden libre de Wii Remotes por USB (11-dic-2026, en `main`)

Los Wii Remote por USB ya no tienen un número fijo. Cambios, todos en `src/input/api/Wiimote/usb/`:

- **Orden de conexión** (`Session::RefreshSeats`): el primer mando que conecta es "Controller 1", el
  segundo "Controller 2"... Antes el número era la posición en el fichero de emparejamientos. Un mando
  que se cae y vuelve recupera su número si sigue libre (se recuerda mientras Cemu está abierto); un
  mando que no había conectado en esa sesión coge el número libre más bajo.
- **8 emparejamientos guardados, 4 conectados** (`MaxBonds` / `MaxRemotes`): antes el límite de 4
  contaba también los guardados y un quinto mando se rechazaba. Al emparejar el noveno se olvida el
  guardado que lleva más tiempo sin usarse y no está conectado (`EnforceBondLimit`).
- El fichero de bonds mantiene el formato, pero ahora se ordena del más reciente al más antiguo y
  puede tener hasta 8 entradas. Una build anterior lee bien un fichero de 4 o menos (aunque numerará
  los mandos según ese orden nuevo) y descarta, sin sobrescribirlo, uno con más de 4.

## Arreglos genéricos adaptados de CemuX (18-dic-2026, en `main`)

Revisado CemuX v1.3.2 (GamesExObscura/CemuX, MPL-2.0). Casi todo lo que añade son parches por juego
atados a título + versión + hash del RPX y funciones grandes solo-Windows (HOME nativo, Double Shot,
enlace con 3DS), que no se han traído. Sí se han adaptado estos arreglos genéricos, un commit cada uno:

- **Botones del Wii Remote al conectar** (`src/input/api/Controller.cpp`): el botón que estuviera
  pulsado al calibrar el mando (A, 1+2 al encenderlo) quedaba anulado toda la sesión. Ya no se
  filtran botones "en reposo" para la API Wiimote. No toca el emparejamiento ni el passthrough USB.
- **Cierre** (`coreinit_Thread.cpp`, `PPCRecompiler.cpp`, `IML/IMLRegisterAllocator.*`): el núcleo
  principal en reposo no miraba la bandera de parada del planificador y el recompilador no podía
  cancelar una función a medias, así que Cemu podía quedarse colgado al cerrar un juego.
- **Fechas de ficheros** (`Filesystem/fsc.*`, `fscDeviceHostFS.*`, `IOSU/fsa/iosu_fsa.cpp`):
  `FSGetStat`/`FSReadDir` devuelven la fecha de creación y modificación de los ficheros del host
  (guardados), en hora local como el reloj emulado. La conversión a hora local es propia, no de CemuX.
- **Heaps de coreinit** (`coreinit_MEM_UnitHeap.cpp`, `coreinit_MEM_ExpHeap.cpp`): el relleno al
  liberar pisaba el enlace de la lista libre; la alineación se calcula sobre la dirección del guest.
- **Intérprete** (`PPCInterpreterHelper.h`, `PPCScheduler.cpp`): tablas de escala PSQ exactas (como
  el recompilador) y no seguir interpretando cuando un callback ya ha retornado.

No hizo falta traer (upstream ya lo tiene): rangos múltiples en la invalidación del recompilador
(922f617) y la reutilización del sysheap. Descartado: la comprobación de `vkBindImageMemory`, que
en CemuX depende de cambios en `LatteTextureVk.cpp` que no se han portado.

Al sincronizar con upstream, los conflictos probables están en `IMLRegisterAllocator.cpp` y
`coreinit_Thread.cpp`. Si upstream arregla alguno por su cuenta, quedarse con la versión de upstream.

## Recuperación tras un fallo del adaptador USB y LEDs al reconectar (24-dic-2026)

Visto en una partida larga de Mario Party 10 con dos Wii Remote: a los 11 minutos el log dice
`USB Bluetooth: Dedicated Bluetooth USB transport failed or disconnected`, los mandos dejan de
responder y ni A ni el SYNC rojo los traen de vuelta hasta pulsar "Pair Wii Remote (SYNC)" en Input
settings; después funcionan, pero con los cuatro LEDs parpadeando el resto de la partida.

- **El adaptador se reabre solo** (`UsbBluetoothHost.cpp`, `Impl::Run`): tras un fallo con el adaptador
  ya abierto el hilo se quedaba dormido hasta que algo lo despertase, y lo único que lo despierta es
  ese botón. Ahora se reabre a los 0,5 s si la sesión llevaba un rato funcionando, cada 3 s si no
  llega a arrancar y cada 30 s tras diez intentos seguidos fallidos.
- **Colgar antes de reiniciar** (`Session::Start`): el adaptador sigue manteniendo los enlaces aunque
  Cemu haya dejado de leerlos, así que el mando parece conectado (LED fijo) y no llama al pulsar
  botones. Con un reset a secas tardaría unos 20 s en darse cuenta (link supervision timeout). Al
  reabrir se manda primero un `Disconnect` por cada enlace que quedó a medias y el reset va después
  (al recibir los `Disconnection Complete`, o a los 750 ms). El mando se apaga al momento y vuelve con
  cualquier botón, en el número que tenía (`m_seats` sobrevive al reinicio).
- **Motivo del fallo en el log**: `transport failed (ACL output timed out)`, `(HCI event input I/O
  error)`, `(adapter unplugged)`... Antes no se sabía qué transferencia había fallado. La causa de
  aquel fallo concreto sigue sin conocerse; si se repite, esa línea lo dirá.
- **Lecturas vacías**: una transferencia de entrada completada con 0 bytes no se volvía a lanzar y
  ese endpoint dejaba de leerse sin dar error.
- **LEDs** (`WiimoteControllerProvider`, `NativeWiimoteController`): el LED solo se mandaba cuando
  cambiaba el número de jugador, y un mando que se cae y vuelve conserva el suyo, así que nadie se lo
  repetía. El proveedor recuerda ahora el LED pedido para cada hueco (`m_leds`), lo reenvía en el
  primer informe válido tras conectar y lo compara con el que el propio mando declara en cada informe
  de estado (nibble alto de los flags, uno por segundo); si no coincide lo reenvía, con un máximo de
  cinco intentos seguidos por si algún clon informa mal. Vale también para mandos por DolphinBar/HID.

## Wii Remote a 200 Hz y muestras de 5 ms en KPADRead (28-dic-2026)

Dos cambios para que los Wii Remote por USB Bluetooth entreguen los datos al juego con la cadencia de
la consola. Probados con cuatro mandos en Mario Party 10 con el módulo Bluetooth original de Wii
(057e:0305).

- **Modo sniff de 5 ms** (`UsbBluetoothProtocol.h`, `Session::RequestSniff`): al quedar listo un
  enlace se manda `Write Link Policy Settings` (0x080d, cambio de rol + sniff) y `Sniff Mode`
  (0x0803, intervalo 8 slots = 5 ms, attempt 1, timeout 0), los mismos valores que usa la Wii. El
  mando pasa de unos 100 informes por segundo a unos 160-190 (no llega a 200; causa sin averiguar).
  Si el mando o el adaptador lo rechazan se reintenta hasta tres veces y el enlace sigue en modo
  activo, como antes. El evento `Mode Change` (0x14) se apunta en el log una vez por cambio.
- **Informes por segundo en Input settings**: bajo el estado del adaptador aparece
  `Input reports per second: controller 1: 185 (sniff 5 ms), ...`, actualizado cada segundo
  (`Session::LinkSummary`, `UsbBluetoothHost::Status`).
- **Muestras intermedias en `KPADRead`/`KPADReadEx`** (`padscore.cpp`, `KpadHistory`): la consola
  muestrea cada 5 ms y entrega todas las muestras desde la lectura anterior, la más nueva primero;
  Cemu devolvía una sola. El tick de 5 ms de padscore graba ahora una muestra de cada Wii Remote real
  (`WPADController::KPADRead(..., history = true)`: botones mantenidos, sticks, movimiento y puntero,
  sin tocar flancos, autorrepetición ni HOME) y la lectura las añade detrás de la suya, que se
  construye exactamente igual que antes. Se descartan las grabadas a menos de 2,5 ms de cualquiera
  de las dos lecturas, con lo que a 60 fps salen 3,33 muestras por lectura. Mario Party 10 pide hasta
  16. Los mandos que no son Wii Remote reales y los juegos que piden una sola muestra no notan nada.

Al sincronizar con upstream, el conflicto probable está en `_KPADRead` de `padscore.cpp`.
