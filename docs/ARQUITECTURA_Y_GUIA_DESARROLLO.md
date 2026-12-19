# Arquitectura, Funcionalidad y Guía de Desarrollo Sistemático: KenshiCoop

> **Proyecto:** KenshiCoop (Mod multijugador cooperativo para *Kenshi*)  
> **Plataforma y Framework:** C++03 / Visual C++ 2010 (v100) x64 sobre RE_Kenshi (0.3.1+) y KenshiLib  
> **Licencia:** AGPL-3.0 (enlazado con KenshiLib bajo GPLv3 sección 13)  
> **Ubicación del Código:** `D:\FolderKenshiModCoop`

---

## 1. Resumen Ejecutivo y Filosofía del Sistema

**KenshiCoop** es una modificación de ingeniería inversa y alto rendimiento que transforma el videojuego para un jugador *Kenshi* (motor Ogre 2.0 "Tindalos" modificado, 64-bit, Havok Physics, MyGUI) en una experiencia multijugador cooperativa de 2 jugadores en tiempo real.

El proyecto se sustenta en tres principios arquitectónicos cardinales:
1. **Modelo de Autoridad Dividida (Split Authority):** El anfitrión (*Host*) es la autoridad máxima sobre el mundo global, tiempo climático/horario, facciones, economía de base y NPCs. Sin embargo, cada cliente (*Join* o *Host*) posee **autoridad absoluta** sobre su propio escuadrón de personajes (*Player Squad Tabs*). Las órdenes, inventarios primarios y acciones de combate de tu escuadrón son generadas por ti y replicadas fielmente en la máquina del compañero.
2. **Conservación Estricta de Entidades (Conservation Ledgers):** En *Kenshi*, duplicar un arma legendaria o destruir accidentalmente un objeto al arrojarlo al suelo destruye la economía y la persistencia del juego. KenshiCoop implementa libros de balance (ledgers) asimétricos: antes de destruir una copia local de un objeto, se debe tener confirmación de que existe en el destino, y ante cualquier desconexión o fallo, el sistema prefiere conservar un duplicado temporal antes que perder la única instancia.
3. **Single-Thread Engine Guarding (SEH & Thread Bridge):** El motor de *Kenshi* es estrictamente monohilo y no tolera accesos concurrentes. Toda la red (ENet/Steam P2P) opera en un hilo aislado de background. La interacción con el motor se realiza exclusivamente dentro del hook del bucle principal de renderizado (`GameWorld::mainLoop_GPUSensitiveStuff`), encapsulada en Structured Exception Handling (SEH de Win32, `__try/__except`).

---

## 2. Mapa Arquitectónico General

```mermaid
flowchart TD
    subgraph RE_Kenshi_Framework ["RE_Kenshi & Kenshi_x64.exe"]
        EXE["Kenshi_x64.exe (Main Thread)"]
        REK["RE_Kenshi (Loader & Hook Manager)"]
        KLIB["KenshiLib (Address Resolution & Detours)"]
    end

    subgraph KenshiCoop_Plugin ["KenshiCoop.dll"]
        EntryPoint["startPlugin() (C++ mangled export)"]
        HookMain["mainLoop_hook (100-125 Hz Frame Tick)"]
        HookTitle["titleUpdate_hook (Menu & Auto-load)"]
        
        subgraph Core_Subsystems ["Núcleo y Puente Concurrente"]
            Inbound["Inbound (Thread-Safe Queues + CriticalSection)"]
            Config["Config (JSON + KENSHICOOP_* Env Vars)"]
            CrashDump["CrashDump (SEH Minidumps Chained to RE_Kenshi)"]
            SessionCtrl["SessionController (State Machine, Epochs, Resets)"]
        end

        subgraph Network_Transport ["Capa de Red (Background Thread)"]
            NetLink["NetLink (ENet Host / Dedicated Thread)"]
            SteamP2P["SteamP2P (Socket Hooks NAT Punching)"]
            SteamInvite["SteamInvite (Steam Overlay Callbacks)"]
        end

        subgraph Engine_Facade ["Fachada del Motor (Engine Abstraction)"]
            EngineCore["Engine.h / EngineInternal.cpp"]
            CharState["EngineCharState (Medical, Limbs, Stats)"]
            Inventory["EngineInventory (Containers, Slots, Drops)"]
            World["EngineWorld (Doors, Buildings, Zones, Time)"]
            UI["EngineUi (MyGUI F2 In-game Window)"]
        end

        subgraph Replication_Engine ["Motor de Replicación (Replicator)"]
            ReplCore["ReplicatorCore (Orchestrator)"]
            Publish["ReplicatorPublish (Delta Sensors, Change Gates)"]
            Drive["ReplicatorDrive (Interp, Locomotion, Snap Gates)"]
            Auth["ReplicatorAuthority (Census, Cell Claims, Adoption)"]
            Items["ReplicatorItems (World Drops, Pickups, Xfers)"]
            SaveSync["SaveXfer (Coordinated Save/Load Streaming)"]
        end
    end

    REK -->|Carga via RE_Kenshi.json| EntryPoint
    EntryPoint -->|Instala Hooks| KLIB
    KLIB -->|Detour| HookMain
    KLIB -->|Detour| HookTitle
    
    HookMain -->|1. Drenar Red| Inbound
    HookMain -->|2. Capturar y Publicar| Publish
    HookMain -->|3. Engine Tick Original| EXE
    HookMain -->|4. Aplicar Replicación| Drive
    
    NetLink <-->|Pushes Raw Packets| Inbound
    NetLink <-->|UDP / Steam Sockets| SteamP2P
    Publish -->|Set Owned Entities / Packets| NetLink
```

---

## 3. Desglose Estructural de Módulos y Clases

El código fuente en `D:\FolderKenshiModCoop\src\` está particionado limpiamente en cinco dominios:

### 3.1 Protocolo de Red (`src/netproto/`)

*   **`Wire.h`**:
    *   Definición pura en **C++03 POD** (Plain Old Data), empaquetada (`#pragma pack(push, 1)` implícito o estructuras alineadas manualmente) para transferencia directa por red sin serializadores pesados.
    *   `PROTOCOL_VERSION`: Entero incremental estricto (actualmente v55). No hay compatibilidad hacia atrás: si las versiones difieren, la conexión se rechaza en el `PKT_HELLO`.
    *   **Canales de ENet:**
        *   `CH_UNRELIABLE` (Canal 0): Flujo continuo a 20 Hz de entidades (`PKT_ENTITY_BATCH`), telemetría de latencia (`PKT_TIME_PING/PONG`) y pistas de cámara (`PKT_CAM_HINT`). Se auto-sana con la siguiente muestra.
        *   `CH_RELIABLE` (Canal 1): Transiciones discretas que no pueden perderse: eventos de vida/muerte/inconsciencia (`PKT_EVENT`), inventarios (`PKT_INV_SNAPSHOT`), depósitos y levantamiento de ítems (`PKT_WORLD_DROP`, `PKT_WORLD_PICKUP`), construcción (`PKT_BUILD_*`), comercio (`PKT_INV_XFER`) y streaming de partidas guardadas (`PKT_SAVE_*`).
*   **`ContentHash.h`**:
    *   Algoritmos rápidos de hash (FNV-1a 32-bit y CRC32) para comparar huellas digitales de inventarios y carpetas completas de guardado.

### 3.2 Núcleo y Concurrencia (`src/plugin/core/`)

*   **`Inbound.h` / `Inbound.cpp`**:
    *   Es el **búfer de intercambio seguro** entre hilos.
    *   Utiliza primitivas Win32 (`CRITICAL_SECTION`) compatibles con VS2010.
    *   Contiene colas segregadas por tipo de datos: `std::deque<InboundEntity>`, `std::deque<InboundEvent>`, `std::deque<InboundInv>`, etc.
    *   El hilo de red únicamente hace `push_back()` protegiendo la sección crítica. El hilo principal del motor ejecuta `drain*()` para extraer lotes enteros en tiempo constante `O(1)` mediante `swap()` con contenedores locales.
*   **`Config.h` / `Config.cpp`**:
    *   Lector desacoplado de configuración. Lee variables de entorno del sistema (`KENSHICOOP_*`) y el archivo JSON opcional `coop_config.json`.
    *   Gestiona banderas de depuración, latencias simuladas, umbrales de snap de interpolación, radios de censo y asignación de rangos de escuadrones (`ownRanks`).
*   **`CrashDump.h` / `CrashDump.cpp`**:
    *   Instala un filtro de excepciones vectorizado no controlado (`SetUnhandledExceptionFilter`) que genera minivolcados detallados (`MiniDumpWithDataSegs | MiniDumpWithIndirectlyReferencedMemory`).
    *   Se encadena limpiamente con el manejador de RE_Kenshi para no impedir los guardados de emergencia originales de este último.
*   **`SessionController`** (en `Plugin.cpp`):
    *   Máquina de estados de la sesión activa: controla la presencia de pares, detección de bordes de recarga del mundo (*world-swap detection*), y la época de red (`sessionEpoch`), evitando que paquetes rezagados de una sesión previa afecten al juego tras recargar partida.

### 3.3 Capa de Red (`src/plugin/net/`)

*   **`NetLink.h` / `NetLink.cpp`**:
    *   Administrador del motor de red **ENet**.
    *   Lanza un hilo de ejecución nativo (`CreateThread`) que corre a ~100 Hz (`enet_host_service`), procesando el socket UDP y distribuyendo eventos.
    *   Provee métodos thread-safe para encolar snapshots fiables hacia el cliente remoto.
*   **`SteamP2P.h` / `SteamP2P.cpp`**:
    *   Túnel P2P de Steamworks. Intercepta las llamadas de socket de ENet mediante punteros a funciones modificadas (*socket-hooking patch*), permitiendo que los paquetes de ENet viajen encapsulados a través de la infraestructura NAT-punching de Steam (`ISteamNetworking`).
*   **`SteamInvite.h` / `SteamInvite.cpp`**:
    *   Escucha eventos del overlay de Steam (`GameLobbyJoinRequested`, invitaciones a amigos) para permitir unirse con un solo clic sin necesidad de ingresar IPs.

### 3.4 Fachada del Motor (*Engine Facade*) (`src/plugin/game/`)

Aisla el motor Kenshi de la lógica del mod. Se compone de una cabecera pública (`Engine.h`) y múltiples unidades de traducción privadas divididas por dominio:

*   **`EngineInternal.h` / `EngineInternal.cpp`**:
    *   Resuelve mediante `KenshiLib::GetRealAddress` los punteros a funciones internas de `Kenshi_x64.exe` durante el inicio del mod.
    *   Implementa macros y envoltorios SEH obligatorios.
    *   Mantiene los tipos de firma `__fastcall` donde el primer parámetro es el puntero implícito `this`.
*   **`EngineCharState.cpp`**:
    *   Lectura y escritura de estados corporales (`CharBody`), poses de trabajo (`WorkPose`), animación de tareas (`Tasker::key()`), modo sigilo, estados médicos (desmembramiento, heridas en extremidades, sangre) y árbol de habilidades/atributos (`CharStats`).
*   **`EngineInventory.cpp`**:
    *   Manipulación atómica de contenedores (`Inventory`), slots de equipo, mochilas anidadas e ítems libres en el suelo.
    *   Garantiza la inserción/extracción correcta sin provocar desbordamientos ni fallos de memoria en las cuadrículas de inventario.
*   **`EngineSpawnCombat.cpp`**:
    *   Creación procedural de proxies visuales mediante `RootObjectFactory::createRandomCharacter`.
    *   Intervención en el combate: reporte de daños calculados (`Damages`), aturdimientos y direccionamiento de ataques.
*   **`EngineUi.cpp`**:
    *   Interfaz nativa renderizada dentro del juego usando **MyGUI 3.2.3** (la biblioteca UI interna de Kenshi).
    *   Crea y gestiona el panel **F2**, botones de estado, cuadros de texto y utilidades de portapapeles para intercambio de IDs de Steam.
*   **`EngineWorld.cpp` & `ZoneQuery.cpp`**:
    *   Control del reloj del mundo, velocidad del juego (pausa/1x/2x/5x), puertas de edificios (bloqueo/desbloqueo), colocación de estructuras construibles y verificación de zonas/celdas cargadas en memoria.

### 3.5 Motor de Replicación y Sincronización (`src/plugin/sync/`)

Es el corazón matemático y lógico de KenshiCoop:

*   **`Replicator.h`**:
    *   Clase maestra que orquesta la captura previa al frame (`publishOwned`, `publishInventories`, `publishWorldItems`) y la aplicación posterior al frame (`applyTargets`, `applyInventories`, `applyWorldItems`).
*   **`ReplicatorCore.cpp`**:
    *   Gestiona el ciclo de vida del replicador, asignación de identidades, particionado de escuadrones locales y remotos (`ownRanks_`), y el registro de contenedores autoritativos.
*   **`ReplicatorDrive.cpp`**:
    *   Aplica el movimiento interpolado a las entidades no poseídas.
    *   Implementa los algoritmos de **convergencia suave y hard-snap**: si una entidad se desvía más de un umbral dinámico (`snapDist_` adaptado a la velocidad), se teleporta directamente; si está cerca, se guía a través del controlador de locomoción del motor (`CharMovement::setDestination`) para mantener las animaciones de marcha naturales.
    *   Aplica la supresión de IA local (`aiSuspend_`) para evitar que el motor de Kenshi sobrescriba con decisiones autónomas la pose recibida del jugador remoto.
*   **`ReplicatorAuthority.cpp`**:
    *   Control de NPCs globales y resolución de conflictos espaciales.
    *   **Censo de amplio radio:** El Host envía periódicamente listas de NPCs existentes dentro de un radio masivo (~2000 unidades). El cliente oculta y congela silenciosamente entidades fantasma que su motor haya generado localmente y que el Host no posea.
    *   **Adopción de NPCs:** Cuando una zona se carga en el cliente, en lugar de generar un clon duplicado si no coincide el handle, busca un NPC local idéntico dentro del radio de adopción (`adoptRadius_`) y lo enlaza al censo del anfitrión.
*   **`ReplicatorItems.cpp`**:
    *   Garantiza la conservación estricta de ítems.
    *   Detecta sueltas de armas (`detectAndPublishWeaponDrops`) y recogidas (`applyWeaponPickups`).
    *   Sincroniza inventarios respetando demoras para arrastres en el cursor (*cursor settle time*).
*   **`Interp.h` / `Interp.cpp`**:
    *   Búfer circular de interpolación temporal de posiciones y orientaciones con *Dead Reckoning* (predicción de trayectoria en base a velocidad vectorial recibida).
*   **`SaveXfer.h` / `SaveXfer.cpp`**:
    *   Sistema de transmisión de partidas guardadas completas.
    *   Detecta cuándo una partida recién guardada en el Host se estabiliza en disco (`armWatch`/`tickWatch`), empaqueta todos los archivos (`quick.save`, subcarpetas de pelotón, texturas de retratos) en fragmentos de ~4 KB, los envía por canal confiable y el cliente los reconstruye atómicamente en una carpeta temporal `__incoming`, verificando hashes CRC individuales antes de reemplazar la carpeta final.

---

## 4. El Objeto Clave: `hand` (Identidad Persistente)

En el motor de Kenshi, un puntero de memoria (`Character*`, `Item*`, `Building*`) es volátil y cambia en cada sesión o recarga. La piedra angular de la replicación es la estructura interna del motor **`hand`**:

```cpp
// Representación lógica del identificador de Kenshi
struct hand {
    itemType     type;             // Tipo de entidad (CHARACTER, ITEM, BUILDING, etc.)
    unsigned int container;        // Identificador del contenedor padre
    unsigned int containerSerial;  // Serial del contenedor padre
    unsigned int index;            // Índice local en el contenedor
    unsigned int serial;           // Número de serie de la entidad
};
```

*   **Propiedad fundamental:** Si ambos jugadores cargan la misma partida (o una partida sincronizada mediante `SaveXfer`), **un `hand` apunta a exactamente la misma entidad lógica en ambas máquinas**.
*   KenshiCoop transmite estos 5 enteros de 32 bits en la cabecera de la mayoría de paquetes. En la máquina receptora, el método nativo del motor `hand::getCharacter()` o `hand::getRootObject()` resuelve el puntero en memoria local en tiempo `O(1)`.

---

## 5. Ciclo de Vida de Ejecución y Flujo por Cuadro (*Tick Lifecycle*)

Cada ciclo de renderizado (~8 a 10 ms, 100-125 Hz), el hook del bucle principal ejecuta la siguiente secuencia inmutable:

```mermaid
sequenceDiagram
    autonumber
    participant Engine as Kenshi (mainLoop_hook)
    participant Inbound as Inbound Queue
    participant Repl as Replicator
    participant Net as NetLink (Thread)
    participant GameState as Kenshi World Memory

    Engine->>Inbound: 1. drainConnects() / drainLeaves()
    Engine->>Inbound: 2. Ingesta de paquetes recibidos (ingest, ingestInv)
    Engine->>Repl: 3. Publicación Pre-Frame (publishOwned, publishInventories, publishWorldItems)
    Repl->>Net: Envío de lotes de entidades y snapshots delta
    Engine->>Repl: 4. Canales de control (syncSpeed, syncTime, syncSpawns)
    Engine->>GameState: 5. Ejecutar mainLoop_orig(gw, time) [Motor Original]
    GameState-->>Engine: Frame simulado por el motor
    Engine->>Repl: 6. Aplicación Post-Frame (applyTargets)
    Note over Repl,GameState: Aplica interpolación, poses y teleports corregidos
    Engine->>Repl: 7. Conciliación de inventarios y mundo (applyInventories, applyWorldItems)
    Engine->>Repl: 8. enforceHostAuthority() (Censo y control de NPCs)
```

---

## 6. Procedimiento Explícito de las Clases y Métodos Clave

A continuación se detalla la responsabilidad operativa de las clases principales para permitir futuras extensiones sistemáticas:

### 6.1 `coop::Config` (`core/Config.h`)
*   `loadConfig(Config& cfg)`:
    *   Lee `coop_config.json` si existe mediante un analizador JSON simple.
    *   Sobrescribe cada campo si existe una variable de entorno `KENSHICOOP_*` homóloga (prioridad de la shell de pruebas).
    *   Parámetros clave: `isHost` (rol), `transport` ("steam" o "udp"), `ownRanks` (conjunto de pestañas de escuadrón que se poseen, ej. `{0}` para host, `{1}` para join).

### 6.2 `coop::NetLink` (`net/NetLink.h`)
*   `startHost(int port, Inbound* inbound)` / `startClient(ip, port, inbound)`: Inicializa la biblioteca ENet, configura canales (0=No confiable, 1=Confiable) y levanta el hilo secundario Win32.
*   `setOwnedEntities(u32 ownerId, const EntityState* arr, unsigned int count)`: Llamado desde el hilo principal con lock de sección crítica para almacenar la instantánea que el hilo de red transmitirá periódicamente.
*   `queueEvent(const EventPacket& ev)` / `queueInvSnapshot(...)`: Encola mensajes garantizados para transmisión por el canal 1.

### 6.3 `coop::engine` (`game/Engine.h` & `game/EngineInternal.h`)
*   `resolve()`: Invoca `KenshiLib::GetRealAddress` sobre cada miembro del motor para encontrar sus direcciones RVA dinámicas. Devuelve una máscara de bits con las capacidades resueltas (`EngineCaps`).
*   `charHandOf(Character* c, ObjectHand& out)`: Extrae el identificador persistente de 5 enteros de un personaje de forma segura.
*   `setDest(Character* c, const Ogre::Vector3& pos, bool shift)`: Envía al personaje hacia un destino en el navmesh sin alterar su pose violentamente.
*   `teleportSnap(Character* c, const Ogre::Vector3& pos, const Ogre::Quaternion& rot)`: Utiliza `CharMovement::_setPositionDirectionAndTeleport` para reubicar física y visualmente la cápsula de colisión del personaje en Havok.
*   `saveGameAs(const std::string& name)` / `loadGame(const std::string& name)`: Envía señales nativas al `SaveManager` de Kenshi.

### 6.4 `coop::Replicator` (`sync/Replicator.h`)
*   `publishOwned(GameWorld* gw, NetLink& net, u32 ownerId)`:
    *   Itera únicamente sobre personajes pertenecientes a los escuadrones que este cliente posee (`ownRanks_`).
    *   Extrae posición, velocidad, estado corporal, acción de tarea (`Tasker`), vida y combate.
    *   Monitorea transiciones de estado: si un personaje pasa a estar KO o Muerto, emite inmediatamente un `PKT_EVENT` confiable antes de transmitir el lote continuo.
*   `applyTargets(GameWorld* gw)`:
    *   Itera sobre el mapa de interpolación `targets_`.
    *   Descarta entidades propias.
    *   Consulta el búfer `Interp` al tiempo de renderizado actual.
    *   Aplica `aiSuspend` en el personaje para que la IA local de Kenshi no anule la pose remota.
    *   Compara distancia física: si la desviación supera el umbral de snap (`gap > snapGate`), ejecuta `teleportSnap`; de lo contrario, dirige al personaje suavemente.

---

## 7. Trampas Críticas del Motor Kenshi (*Gotchas* de Ingeniería Inversa)

Quien trabaje sobre este proyecto debe acatar estrictamente estas reglas documentadas en `docs/REPLICATION_PITFALLS.md` y `docs/API_REFERENCE.md`:

1. **Presupuestar en milisegundos, jamás en ticks de frame:**
   *   El bucle de Kenshi corre a 100-125 Hz (~8-10 ms por tick). Un contador de "3 ticks" equivale a solo 25-30 ms, lo cual es casi instantáneo. Cualquier temporizador de estabilización, reintento o descarte debe medir tiempo real (`nowMs()` con `GetTickCount()`).
2. **Nunca emitir un veredicto destructivo en base a una única lectura fallida:**
   *   El motor de Kenshi hace streaming de celdas y purgas de punteros en tiempo real. Un `RootObject*` puede dar nulo durante 1 cuadro al cruzar una celda o durante un cambio de animación. Tratar esa ausencia momentánea como "el objeto ha sido destruido permanentemente" genera desincronizaciones catastróficas.
3. **Asimetría de costos (Conservación de objetos):**
   *   Conservar un ítem duplicado por error cuesta únicamente un puntero stale hasta la próxima lectura. Destruir por error el último ítem existente borra permanentemente el equipo del jugador. **Regla:** Ante la duda, no destruir.
4. **Restricciones físicas de contenedores en Kenshi:**
   *   Un personaje de Kenshi posee exactamente **dos** ranuras de armas. Ni la cuadrícula general ni la mochila permiten equipar una tercera arma como arma activa. Cualquier código que intente forzar un ítem de arma fuera de sus slots legítimos fallará silenciosamente retornando falso.
   *   `getObjectsWithinSphere` es notoriamente impreciso dentro de ciudades debido a los octrees de edificios estáticos. No confíes en escaneos espaciales como única fuente de verdad dentro de poblaciones.

---

## 8. Entorno de Desarrollo, Compilación y Herramientas

### 8.1 Requisitos del Toolchain

Debido a que *Kenshi* fue compilado con Visual Studio 2010 y enlaza directamente con Ogre y Boost compilados en esa época, **el plugin DEBE compilarse obligatoriamente con el conjunto de herramientas Visual C++ 2010 (v100) x64**.
*   **Compilador:** VC++ 2010 (v100) x64 (incluido en Windows SDK 7.1 o Visual Studio 2010 SP1).
*   **MSBuild:** Puede ser invocado desde Visual Studio 2022 Build Tools siempre que apunte a las cabeceras y librerías de v100 mediante la variable `/p:PlatformToolset=v100`.
*   **Estándar C++:** Debe respetarse **C++03**. No utilizar características de C++11/14/17 (no usar `auto`, `nullptr`, `<thread>`, `<chrono>`, expresiones lambda ni enums con ámbito `enum class`). Usar `0` o `NULL`, bucles iteradores tradicionales y tipos de enteros estándar Win32 (`DWORD`, `unsigned int`, `u32`, etc.).

### 8.2 Proceso de Compilación

En una consola de comandos de Windows (cmd.exe):

```cmd
:: Compilación del plugin para desarrollo y pruebas automatizadas (con escenarios):
cmd /c scripts\build_plugin.cmd Harness

:: Compilación optimizada para publicación a usuarios (sin escenarios de prueba):
cmd /c scripts\build_plugin.cmd Release
```

El script `build_plugin.cmd` configura automáticamente las rutas hacia `third_party/KenshiLib_deps` y `third_party/enet`, e invoca a MSBuild con las opciones `/p:Configuration=%CONFIG% /p:Platform=x64 /p:UseEnv=true`.

### 8.3 Despliegue Local Rápido

Para copiar la DLL compilada a las instalaciones de prueba locales:
```cmd
cmd /c scripts\deploy.cmd
```

---

## 9. Guía Sistemática para Desarrollar Nuevas Funcionalidades

Para extender este mod de manera limpia y sin corromper la arquitectura, sigue estos procedimientos estandarizados:

### 9.1 Procedimiento: Agregar un Nuevo Paquete a la Red (`Wire.h`)

1. **Definir el identificador del paquete:**
   * Abre `src/netproto/Wire.h`.
   * Agrega un nuevo enum en `PacketType` (ej. `PKT_WEATHER = 49`).
   * **Importante:** Incrementa `PROTOCOL_VERSION` (ej. de 55 a 56) y documenta el motivo del cambio.
2. **Definir la estructura del paquete (C++03 POD):**
   ```cpp
   struct WeatherPacket {
       u8  pktType;      // PKT_WEATHER
       u8  weatherId;    // Identificador climático
       u16 intensityQ;   // Intensidad cuantizada
       u32 zoneKey;      // Clave de zona
   };
   ```
3. **Crear la estructura puente en `Inbound.h`:**
   * Agrega `struct InboundWeather { u32 ownerId; WeatherPacket pkt; };`
   * Agrega la cola `std::deque<InboundWeather> weatherQueue_;` protegida por la sección crítica de `Inbound`, y su método de drenado `drainWeather(std::deque<InboundWeather>& out)`.
4. **Procesar en `NetLink.cpp`:**
   * En `handlePacket()`, agrega el `case PKT_WEATHER:` que lee el payload y hace `inbound_->pushWeather(peerId, pkt)`.
   * Agrega el método emisor `queueWeather(const WeatherPacket& pkt)` en `NetLink`.

### 9.2 Procedimiento: Hookear una Nueva Función del Motor Kenshi

1. **Localizar la función en KenshiLib:**
   * Explora `third_party/KenshiLib_deps/KenshiLib/Include/kenshi/`.
   * Identifica si la función es virtual o no virtual. Si es virtual, busca su gemela no virtual `_NV_<nombre>` para poder obtener su dirección RVA.
2. **Declarar el puntero en `EngineInternal.h`:**
   ```cpp
   typedef void (__fastcall* SetWeatherIntensityFn)(WeatherManager* self, int weatherId, float intensity);
   extern SetWeatherIntensityFn g_setWeatherIntensity;
   ```
3. **Resolver la dirección en `EngineInternal.cpp`:**
   ```cpp
   SetWeatherIntensityFn g_setWeatherIntensity = 0;
   // Dentro de engine::resolve():
   g_setWeatherIntensity = (SetWeatherIntensityFn)KenshiLib::GetRealAddress(&WeatherManager::_NV_setWeatherIntensity);
   ```
4. **Instalar Detour (si se necesita interceptar la ejecución del juego):**
   * Si se desea alterar o capturar el comportamiento cuando Kenshi lo llama:
   ```cpp
   // En Plugin.cpp o EngineInternal.cpp:
   SetWeatherIntensityFn g_origWeatherIntensity = 0;
   void __fastcall hook_setWeatherIntensity(WeatherManager* self, int id, float val) {
       // Tu lógica de captura previa...
       g_origWeatherIntensity(self, id, val); // Llamada original
       // Tu lógica posterior...
   }
   // En la inicialización:
   KenshiLib::AddHook(KenshiLib::GetRealAddress(&WeatherManager::_NV_setWeatherIntensity),
                      &hook_setWeatherIntensity, &g_origWeatherIntensity);
   ```
5. **Encapsular siempre con SEH en la llamada pública de `Engine.h`:**
   ```cpp
   void setWeather(int id, float intensity) {
       __try {
           if (g_weatherMgr && g_setWeatherIntensity)
               g_setWeatherIntensity(g_weatherMgr, id, intensity);
       } __except (EXCEPTION_EXECUTE_HANDLER) {
           coop::logErrLine("[engine] SEH fault in setWeather");
       }
   }
   ```

### 9.3 Procedimiento: Agregar un Canal de Sincronización en `Replicator`

1. **Definir la cadencia:** Decide si es un flujo continuo por cuadro (como la posición en `publishOwned`) o un canal muestreado de baja frecuencia (~1 Hz, como puertas o facciones).
2. **Implementar el detector de cambios (*ChangeGate*):**
   * En `publishSomething(const SyncContext& ctx)`:
   * Lee el estado del motor.
   * Compara contra el valor previo almacenado en la caché local (`lastSent_`).
   * Si ha cambiado o ha transcurrido el tiempo de reenvío seguro (*safety resend*, típicamente 5-10 segundos), encola el paquete en `NetLink` y actualiza la caché.
3. **Implementar el receptor:**
   * En `applySomething(const SyncContext& ctx)`:
   * Drena los paquetes recibidos desde `Inbound`.
   * Verifica la secuencia para descartar paquetes viejos/desordenados.
   * Aplica el cambio en el motor mediante la fachada `coop::engine`.
   * **Importante:** Actualiza la línea base local *antes* de escribir en el motor para evitar ecos infinitos de replicación.

### 9.4 Procedimiento: Validación con Escenarios y Pruebas Automatizadas

El proyecto cuenta con un potente arnés de pruebas automatizadas en PowerShell y C++:
*   Para probar un comportamiento sin tocar el teclado ni abrir interfaces, se escribe un escenario derivado de `Scenario` en `src/plugin/test/`.
*   El escenario se activa mediante la variable `KENSHICOOP_SCENARIO=<nombre>` o el script de PowerShell:
    ```powershell
    powershell -ExecutionPolicy Bypass -File scripts\run_test.ps1 -Scenario combat_kill
    ```
*   `run_test.ps1` despliega las partidas fijas desde `fixtures/saves/`, levanta dos instancias locales del juego (Host y Join), las sincroniza, ejecuta el escenario durante los segundos estipulados, extrae los archivos de registro (`KenshiCoop_host.log` y `KenshiCoop_join.log`) y los somete a las reglas de oráculo (`scripts/CoopOracles.psm1`) para emitir un veredicto matemático `PASS` o `FAIL`.

---

## 10. Conclusión

La arquitectura de KenshiCoop resuelve el problema de dotar de multijugador a un motor monohilo heredado mediante una combinación rigurosa de:
*   Aislamiento concurrente (hilo de red vs hilo de juego).
*   Identificadores universales basados en el diseño interno de Kenshi (`hand`).
*   Tolerancia a fallos mediante SEH y políticas asimétricas de conservación.
*   Control adaptativo de interpolación de movimiento y censo de NPCs.

Cualquier trabajo futuro sobre este repositorio debe seguir el estándar C++03 v100, mantener el encapsulamiento SEH en cada interacción con la memoria del juego y someter los cambios al pipeline de pruebas de regresión automatizadas.
