# ngx_cache_purge

[README](README.es.md) · [Directivas](DIRECTIVES.es.md)

<a id="execution-model"></a>

## Modelo de ejecución

Una **tarea** es una operación con comodín o `purge_all`. Un **lote** es el número de tareas que procesa un worker antes de una pausa. Un **paso** es una parte acotada del recorrido incremental; una tarea puede necesitar muchos pasos.

Con generaciones, un barrido físico por ruta y espacio de nombres agrupa todas las invalidaciones aceptadas. Las páginas REFRESH son operaciones HTTP separadas, no tareas de la cola de purga.

Un espacio de nombres agrupa claves que comparten reglas de invalidación. Su época, sus contadores de generación y sus reglas viven en la memoria compartida. Un reinicio completo restablecería cada clave a la generación 1 y haría inalcanzable cada archivo de caché existente, así que el módulo puede persistirlas en un directorio de estado y restaurarlas en el siguiente arranque, pero solo cuando el estado persistido es de confianza de forma demostrable. Compartir un espacio de nombres entre rutas de caché comparte la invalidación, mientras que la limpieza solo afecta a la ruta señalada. Véase [ajuste del rendimiento](#performance-tuning) antes del despliegue.

| Petición y configuración | Recorrido de archivos | Finalización HTTP |
|---|---|---|
| Clave exacta heredada, con o sin Vary | Worker de la petición; Vary añade un recorrido | Tras la operación |
| Comodín o `purge_all`, cola desactivada | Worker de la petición, recorrido síncrono | Tras el recorrido |
| Tarea en segundo plano, pool seleccionado | Una tarea de pool por worker a la vez | `202` tras admisión |
| Tarea en segundo plano sin pool utilizable | Bucle del worker, pasos incrementales | `202` tras encolar |
| Capacidad/asignación agotada | La petición espera admisión sin recorrer archivos | `202` tras admisión |
| PURGE por generaciones, cualquier clave | Barrido diferido del espacio de nombres; sin abrir/borrar archivos en la petición | `200 invalidated` tras publicación y admisión |
| Endpoint REFRESH | Exploración acotada y hasta 32 comprobaciones HEAD secuenciales | JSON `200` con campos de finalización y continuación |

Las filas sin generaciones describen el comportamiento anterior. Una petición por generaciones que espera capacidad devuelve `200` tras admisión, no `202`.

Cada paso termina tras un máximo de 64 iteraciones de directorio o al observar 5 ms transcurridos. El presupuesto incluye entradas omitidas y finales de directorio; no limita una llamada al sistema individual.

Para trasladar la E/S de fondo a hilos, compile con `--with-threads` y declare un pool del núcleo en el contexto **main**, fuera de `http`:

```nginx
thread_pool default threads=2;
```

`cache_purge_thread_pool <name>` selecciona un pool existente en `http`, `server` o `location`. Por defecto usa `default`, que NGINX crea con valores estándar si se referencia sin declararlo. Otros nombres requieren `thread_pool`. La selección se hereda; la primera petición aceptada elige el ejecutor del trabajo agrupado. Cada worker tiene pools propios. Si el pool está lleno, se reintenta el envío a los 10 ms conservando la plaza de admisión, sin iniciar recorrido síncrono. Sin soporte de hilos, en Windows, en modo de proceso único o si reload elimina el pool de una tarea antigua, se usa el cursor incremental.

REFRESH usa el pool seleccionado para un explorador adicional por worker. Las subpeticiones HTTP nativas se ejecutan en el bucle de eventos; el hilo de E/S nunca accede a su estado.

Cola e índice usan el mutex slab para cambios estructurales. Admisión y callbacks de fondo usan trylock y temporizadores de reintento. Las tareas pendientes **y en ejecución** permanecen en la rbtree de cadenas del núcleo por ruta; comparar claves completas resuelve colisiones hash. Las operaciones cuestan `O(log Q)` para `Q` tareas sin terminar; buscar la ruta es lineal respecto a las rutas registradas. Listas `ngx_queue_t` siguen el trabajo pendiente y activo. La primera duplicación activa solicita repetición; las siguientes se agrupan con ella. Tras la pasada actual, la repetición va al final de la cola para no perder un PURGE posterior. Un flujo continuo puede provocar más pasadas. La plaza se libera al finalizar definitivamente. E/S y formateo de respuestas ocurren fuera del bloqueo.

La rbtree solo deduplica limpieza física. Las reglas de generación viven en tries de bytes acotadas de otra zona SHM. Un barrido estricto tiene identidad de índice distinta de una tarea de clave heredada; REFRESH usa la misma ruta de limpieza.

Cola llena o fallo de asignación mantiene la petición esperando con temporizador de 10 ms y gestión nativa de desconexión. Peticiones y handlers de limpieza permanecen en su worker; SHM nunca guarda sus punteros. No se desactiva la lectura de toda una conexión HTTP/2 o HTTP/3. La presión de cola no genera 429/503; un PURGE corto ya leído no garantiza TCP Zero Window. Las esperas consumen memoria y conexiones: aplique timeouts y políticas de admisión del núcleo al presupuesto de conexiones.

Las tareas aceptadas conservan claves, nombres de pool y protección temporal durante reloads normales. Una duplicación nueva actualiza la protección pendiente o de la siguiente repetición. Desactivar nuevas admisiones conserva el trabajo aceptado. Un worker en cierre ordenado termina su pasada sin tomar otra tarea. La salida rápida devuelve una tarea incremental incompleta a la cola, sin completar el recorrido en el hook de salida. El cierre nativo del pool gobierna la vida de las tareas enviadas a hilos.

Épocas de PID/slot identifican asignaciones. Cada segundo, los workers comprueban hasta 64 registros activos por pasada y reencolan trabajo cuyo propietario terminó. Recupera asignaciones abandonadas; no es un diario transaccional. Un fallo al modificar listas compartidas o slab puede corromper el estado y exigir reinicio. Borrados justo antes del fallo pueden faltar en métricas. Pendientes y repeticiones necesitan un worker activo: drene antes de parar si importa la finalización. La cola no es persistente.

Los diseños internos de la cola no son una ABI de actualización. Cambiar a una compilación con otro diseño exige reinicio completo, drenando antes el trabajo que deba terminar. Reload de la misma compilación reutiliza la zona.

El borrado es best effort. `202` confirma aceptación, no borrado; una pasada completa no es una instantánea atómica. Peticiones concurrentes pueden crear entradas durante o después; los errores se registran. Comodines y purgas completas eliminan archivos sin actualizar síncronamente todos los nodos nativos. Las operaciones exactas y Vary invalidan los nodos coincidentes.

Las pasadas fallidas se repiten a los 100 ms, 1 s y 10 s, como máximo tres veces. Las tareas diferidas conservan su plaza de admisión/deduplicación y permiten otras tareas. Un PURGE nuevo reinicia la ventana. Tras agotar intentos se retira la tarea y se registra un error; consulte `cleanup.exhausted` y repita tras reparar el almacenamiento. La invalidación por generaciones sigue siendo efectiva aunque falle el borrado. Archivos ausentes son carreras esperadas; los malformados se omiten sin reintentos infinitos.

<a id="the-clean-restart-contract"></a>

### El contrato de reinicio limpio

El contrato es: restaurar solo lo de confianza; en caso contrario, arrancar en frío; nunca resucitar.

- **Arranque en frío.** Un arranque que no encuentra una instantánea de confianza comienza con una época nueva de diez dígitos del CSPRNG del sistema operativo. Cada archivo de caché existente del espacio de nombres sigue inalcanzable hasta que se vuelve a solicitar, de modo que el origen ve fallos de caché para todo el espacio de nombres hasta que la caché esté caliente. Las entradas invalidadas nunca vuelven: sus archivos llevan la época antigua o una generación por debajo de la línea base restaurada.
- **Restauración en caliente.** El master restaura `<hex(name)>.state` solo cuando se cumplen todas estas condiciones: no hay marcador dirty `<hex(name)>.running`; un lease de restauración CLEAN en `/var/lib/ngx-cache-purge` que nombra exactamente esta ruta de estado, esta época, este serial y esta línea base; un directorio padre del directorio de estado que pertenezca al master y no sea escribible por grupo ni por otros; una instantánea y un registro de linaje que sean archivos normales propiedad del master con un único enlace y sin permisos para grupo ni otros; un registro de linaje cuyo digest SHA-1 de los bytes completos de la instantánea y de sus campos de cabecera coincida; y una instantánea que pase la validación completa de formato en un modelo temporal privado antes de tocar ningún estado compartido. Cualquier fallo se registra con su motivo y el espacio de nombres arranca en frío; nada se restaura parcialmente.
- **El estado no fiable nunca resucita.** Una ejecución degradada revoca la restauración automática antes de servir envenenando el registro de linaje; una ejecución que no puede publicar un lease RUNNING antes de su primera mutación no cachea en absoluto. El módulo nunca borra la instantánea ni el registro de linaje.
- **Sin época segura, no hay caché.** Cuando no puede establecerse una época segura —sin aleatoriedad del sistema operativo, con un directorio de estado que no puede usarse de forma duradera, con un segundo master vivo reteniendo el bloqueo, o con un padre de linaje o un directorio de control no fiables—, la caché del espacio de nombres se desactiva y cada petición pasa al origen hasta que nginx se reinicia. No hay repuesta a un contador predecible.
- **La persistencia nunca detiene nginx.** Cada caso anterior se registra y se muestra en la [respuesta de estado](DIRECTIVES.es.md#cache_purge_queue_status) como `persistence: degraded` o `disabled` con un `degraded_reason`; véase la [tabla de motivos](DIRECTIVES.es.md#namespace-degraded-and-disabled-modes).

<a id="shutdown-early-and-final-snapshots"></a>

### Apagado: instantáneas tempranas y finales

| Despliegue | Qué ocurre con SIGTERM/SIGQUIT | Tras un kill forzado |
|---|---|---|
| Master en primer plano (`daemon off`, por ejemplo un contenedor que ejecuta nginx en primer plano) y modo de proceso único | Un hilo watchdog propiedad del master observa el apagado y toma una instantánea temprana acotada y de mejor esfuerzo mientras los workers aún están saliendo; la salida final del master vuelve a confirmar | El CLEAN temprano sobrevive si se completó; si no, el marcador dirty permanece y el siguiente arranque es en frío |
| `daemon on` por defecto | El módulo no inicia deliberadamente ningún watchdog en un master demonio, así que no se toma ninguna instantánea temprana; solo confirma la salida final del master. En un reload solo se adhiere mientras siga en ejecución un hilo watchdog de una encarnación anterior | El siguiente arranque es en frío |

La instantánea temprana está acotada: como máximo 50 intentos separados por unos 100 ms (aproximadamente cinco segundos), sin reintento sin límite y sin E/S de archivo en el manejador de señales. El primer intento marca el espacio de nombres como draining: toda invalidación PURGE o REFRESH posterior se rechaza y se registra, y el cliente no recibe respuesta de éxito, de modo que ninguna mutación puede seguir a la instantánea que retira el marcador dirty.

Ambas instantáneas usan un único orden de publicación: instantánea → registro de linaje de confianza → lease CLEAN → retirada del marcador running con el fsync de su directorio. Cada ventana —escritura, fsync, close, rename, fsync de directorio, publicación de linaje o lease, retirada del marcador— falla de forma cerrada (fail-closed): el marcador dirty permanece o se restaura, y una publicación fallida nunca declara un estado limpio confirmado.

| Instantánea temprana | Instantánea final | Resultado para el siguiente arranque |
|---|---|---|
| ok | ok | reinicio CLEAN normal |
| ok | fallo | el CLEAN temprano se conserva; el marcador dirty no se recrea |
| fallo | ok | la instantánea final lo cubre |
| fallo | fallo | ningún CLEAN de confianza; el siguiente arranque rota la época |

Un `<hex(name)>.*.tmp` obsoleto dejado por un fallo se barre en el siguiente arranque bajo el bloqueo de estado. Un SIGKILL arbitrario no está cubierto por ninguna promesa: un kill durante una instantánea deja como máximo un archivo temporal y el marcador dirty, y el siguiente arranque es en frío. Solo los puntos de confirmación y los instantes de fallo probados son fail-closed.

`nginx -t` y `nginx -T` nunca crean un watchdog, registran manejadores atfork ni escriben estado persistido. Un reload conserva el estado del espacio de nombres en la memoria compartida, el master conserva sus descriptores, los workers y ayudantes de caché nuevos vuelven a cerrar sus descriptores heredados, y en una ejecución con watchdog (master en primer plano o modo de proceso único) el ciclo más reciente se publica en él. Una degradación en tiempo de ejecución, por ejemplo un watchdog que no puede reiniciarse tras un fork, revoca la restauración durante el resto de la ejecución: degrada el espacio de nombres, o desactiva su caché cuando el registro de linaje no puede revocarse, y en ambos casos ya no se escribe ninguna instantánea temprana ni final para él.

Una excepción estrecha a «la persistencia nunca detiene nginx»: el master bloquea todas las señales solo en torno a la creación del hilo watchdog y siempre restaura la máscara anterior. Si la máscara sigue sin poder restaurarse tras un reintento acotado, el proceso registra `[emerg]` y sale con estado 2, porque un nginx de proceso único que siguiera ejecutándose con TERM/HUP bloqueados nunca podría detenerse ni recargarse de nuevo. Esto es estado de control de proceso no recuperable, no una política de fallo de persistencia; la indisponibilidad ordinaria del watchdog sigue degradando y sirviendo.

<a id="mutation-commits-and-snapshots"></a>

### Confirmaciones de mutación e instantáneas

Una invalidación de generación es una secuencia duradera, no un único almacenamiento: comienza bajo el bloqueo del espacio de nombres, avanza el serial, aplica el cambio de regla (una regla exacta o de prefijo o el reinicio de todo el espacio), publica la generación que hace visible la regla para las búsquedas y confirma. El estado compartido registra la evidencia de confirmación —`committed_serial`, `mutation_in_progress`, `poisoned`, visibles en la [respuesta de estado](DIRECTIVES.es.md#cache_purge_queue_status)— y cada instantánea la consulta antes de publicarse: mientras una mutación esté sin terminar, ninguna instantánea puede publicarse limpia. El intento temprano solo se rechaza; el intento final se rechaza y fija `poisoned`, porque los workers ya no están y la evidencia sin terminar significa un mutador muerto. Un worker matado entre los pasos duraderos deja por tanto evidencia que mantiene el marcador dirty en su sitio, y el siguiente arranque rota la época en lugar de revocar jamás una entrada invalidada.

Los pasos vuelven a adquirir el bloqueo del espacio de nombres entre sí, de modo que un worker matado a mitad de una mutación libera el bloqueo en lugar de bloquear el espacio de nombres. Un bloqueo permanente queda fuera de alcance por diseño: los mutex de zona compartida de nginx no son robustos, así que un proceso matado mientras retiene el mutex de admisión o el del espacio de nombres deja ese mutex bloqueado hasta un reinicio completo. Ese estado no se recupera ni se afirma que se recupere; el marcador dirty sigue haciendo que el siguiente arranque falle de forma cerrada.

<a id="trust-model"></a>

### Modelo de confianza

- **Privilegios reales, no etiquetas.** La confianza se decide a partir del UID efectivo del master y del usuario worker de la configuración core. Un master que no es root no puede cambiar de usuario, así que sus workers comparten siempre su UID; un master root con `user root` también lo comparte. Un master y unos workers con el mismo UID no tienen dominio de confianza separado, y no existe opt-in: una ejecución así nunca restaura ni publica una instantánea. Se ejecuta sin persistencia (una época nueva en memoria, la invalidación se mantiene en memoria, no se escribe ningún estado restaurable) solo mientras el registro de linaje pueda revocarse, es decir, mientras el directorio padre del directorio de estado pertenezca al master y no sea escribible por grupo ni por otros. En caso contrario la caché se desactiva y las peticiones pasan al origen, con la causa aún mostrada como `same-uid` y `persistence: "disabled"`. Un worker ordinario totalmente comprometido no obtiene ningún canal hacia un master root: no retiene ningún descriptor hacia el directorio de estado tras `init_process`, no puede desbloquear lo que ya no retiene y no puede mantener vivo el bloqueo tras la salida del master.
- **Rutas protegidas.** El directorio de estado, su directorio padre (que contiene el registro de linaje), el directorio de control `/var/lib/ngx-cache-purge` y su padre, y cada antecesor relevante deben seguir sin ser escribibles por un atacante durante toda la vida de la caché. El código rechaza las rutas que actualmente no son de confianza; no detecta, y no puede detectar, una reversión completa realizada fuera del límite asumido. Tras cualquier violación de este tipo el operador debe restablecer el estado o usar una ruta nueva (véase la [guía de migración](MIGRATION.es.md#resetting-and-recovering-namespace-state)); reparar permisos por sí solo no es un procedimiento de recuperación, y un ancla de confianza no reversible queda fuera del alcance.
- **Integridad de linaje, no autenticación.** El registro de linaje vincula la instantánea completa con una cadena SHA-1 de un solo búfer. Detecta un cuerpo reemplazado o revertido escrito desde dentro del directorio de estado; no es autenticación frente a un escritor malicioso con el mismo UID, que de entrada nunca obtiene un espacio de nombres restaurable.
- **Lo que la frontera no protege: las reglas mismas.** Las reglas, la época y los contadores de generación viven en memoria compartida en la que cualquier worker puede escribir. Un apagado limpio las persiste tal como están, y el master no puede distinguir un PURGE legítimo de un cambio hecho por un worker comprometido. Restablezca el estado tras el compromiso de cualquier worker (véase la [guía de migración](MIGRATION.es.md#resetting-and-recovering-namespace-state)); de lo contrario el próximo reinicio restaura las reglas modificadas como fiables.
- **Bloqueos OFD de Linux.** El master toma un bloqueo exclusivo open-file-description sobre `<state-directory>/.lock` y conserva los descriptores del directorio de estado y del bloqueo durante toda la ejecución; los workers, el gestor de caché y el cargador de caché solo cierran descriptores heredados. OFD cubre únicamente el bloqueo y la vida útil de la descripción de archivo abierta, y no da ninguna garantía de plataforma más amplia. No hay repuesta a un bloqueo de proceso heredado ni un proceso de bloqueo separado: sin el backend de descriptor anclado o el backend OFD el espacio de nombres se ejecuta sin persistencia. Un segundo master vivo (actualización binaria, segundo contenedor) desactiva la caché del espacio de nombres durante toda la vida de ese master en lugar de arriesgar dos escritores. Nada la reactiva en tiempo de ejecución, ni siquiera después de que el primer master haya terminado y liberado el bloqueo; solo un master que arranque después de que el anterior haya terminado restaura con normalidad (véase la [guía de migración](MIGRATION.es.md#binary-upgrade)).
- **Descriptores retenidos.** Un worker que conservara de algún modo una copia del descriptor de bloqueo heredado antes de que se ejecute `init_process` podría mantener vivo el bloqueo tras la salida del master. El bloqueo sigue retenido hasta que ese proceso desaparezca; un master que arranque mientras tanto lo encontrará retenido y funcionará con su caché desactivada (`lock-contention`) durante toda su vida, por lo que sigue siendo necesario un reinicio completo. Esa ventana transcurre antes de procesar cualquier petición, y el cgroup de un contenedor recoge los procesos restantes; un despliegue en un host lo acepta como riesgo residual.
- **Ámbito de plataforma.** La persistencia está implementada para Linux con el backend relativo al descriptor y bloqueos OFD. En otras plataformas POSIX un espacio de nombres se ejecuta sin persistencia. En Windows la comprobación previa de confianza, el paso de bloqueo, las comprobaciones de linaje y lease y la restauración se excluyen en compilación, y Windows queda fuera del contrato de persistencia soportado. Tal como está construido, un espacio de nombres de Windows arranca por tanto como activo y su entrada de estado no muestra ningún campo `persistence`, pero nunca se restaura nada, mientras que en el apagado sí se escribe una instantánea. Esto describe el binario, no un comportamiento soportado.
- **Exclusiones.** El estado compartido entre versiones distintas del módulo y los sistemas de archivos de red quedan fuera de la garantía de confianza; un reload que encuentra otra disposición de estado compartido o una instantánea de otra versión de formato se rechaza en lugar de interpretarse.

<a id="origin-load"></a>

### Carga del origen

- Un arranque en frío, por cualquier motivo (primer arranque, apagado sucio, instantánea fallida o no fiable, ejecución degradada), cambia la época: cada archivo de caché existente del espacio de nombres pasa a ser inalcanzable y cada petición es un fallo de caché en el origen hasta que la caché vuelve a estar caliente. Programe los reinicios en consecuencia y espere tráfico al origen proporcional al tamaño del espacio de nombres.
- Un espacio de nombres desactivado pasa cada petición al origen hasta que nginx se reinicia; el módulo nunca vuelve atrás en tiempo de ejecución, de modo que un entorno oscilante no puede encender y apagar la caché.
- Una restauración en caliente conserva la época y las reglas, pero el cargador de caché nativo sigue teniendo que reconstruir su propio índice en memoria compartida desde disco antes de que se reanuden los aciertos. El módulo no altera ni mide ese paso; no existe ninguna medición de aciertos/fallos ni de amplificación del origen tras un reinicio para esta implementación.
- Un fallo de persistencia durante el apagado puede retrasar la instantánea temprana hasta unos cinco segundos antes de que se ejecute la instantánea final. Deje margen al tiempo de espera de parada; un kill que llega antes de que se complete cualquier instantánea deja el siguiente arranque en frío.

<a id="reading-cache-files"></a>

### Lectura de archivos de caché en modo de generaciones

Un explorador de caché, precargador o informe de uso no puede deducir la validez de una generación solo de los archivos: tras una invalidación pueden quedar archivos obsoletos sin sustituto. La línea `KEY:` de un archivo de generación es `p4:<namespace>:<epoch>:<generation>:<logical key>`. El [endpoint de estado](DIRECTIVES.es.md#cache_purge_queue_status) expone el estado del espacio de nombres. La generación vigente de una clave es `baseline`, salvo que una regla exacta o de prefijo la haya elevado; la respuesta no incluye esas reglas.

| Estado del espacio de nombres del archivo | Veredicto |
|---|---|
| El espacio de nombres no aparece en la lista | `unknown` |
| La época del archivo difiere de `epoch` | `stale` |
| La época coincide; la generación del archivo es inferior a `baseline` | `stale` |
| La época coincide; la generación es al menos `baseline`; `rules` es `false` | `live` |
| La época coincide; la generación es al menos `baseline`; `rules` es `true` | `unknown` |

Aquí, **live** solo significa que el archivo no está obsoleto según la generación del espacio de nombres; no confirma la frescura del contenido, la validez del TTL ni un HIT de caché de NGINX. Con `namespaces_complete=false`, las entradas devueltas siguen siendo utilizables y los espacios omitidos son desconocidos.

Un archivo de generación superior con el mismo espacio de nombres, época y clave lógica demuestra que el de generación inferior está obsoleto: la generación vigente nunca disminuye dentro de una época. En los demás casos, mantenga el veredicto unknown.

Lea el estado antes y después del recorrido, emparejando entradas por nombre del espacio de nombres. Use los veredictos basados en el estado solo si el espacio aparece en ambas respuestas y `epoch`, `baseline` y `serial` no cambian. Si falta o cambia el estado, descarte los veredictos de ese espacio. Compare las épocas solo por igualdad. Estas observaciones no impiden invalidaciones posteriores.

Una cola de limpieza vacía no demuestra validez. Una petición iniciada antes de la invalidación puede escribir un archivo de la generación antigua después de terminar la limpieza. El archivo permanece hasta otra limpieza o su expulsión por el caché nativo. Además, la limpieza solo afecta a la ruta de caché de la location de PURGE, mientras que un espacio de nombres puede abarcar varias rutas.

---

<a id="performance-tuning"></a>

## Ajuste del rendimiento

`queue_size` limita trabajo sin terminar, `batch_size` agrupa tareas por worker y `throttle_ms` separa lotes. Mida latencia, contención de disco y edad de cola antes y después de ajustar. Más capacidad no aumenta el ritmo de vaciado.

Estas configuraciones son puntos de partida, no afirmaciones sobre hardware. Las columnas omiten el prefijo común `cache_purge_`.

| Carga / presupuesto de almacenamiento | `queue_size` | `batch_size` | `throttle_ms` |
|---|---:|---:|---:|
| Host o almacenamiento limitado | 512 | 5 | 25ms |
| Punto de partida general | 2048 | 20 | 10ms |
| Almacenamiento rápido con margen medido | 8192 | 50 | 5ms |
| Ráfagas cortas con vaciado conservador | 8192 | 5 | 50ms |

Por ejemplo, la configuración general:

```nginx
cache_purge_background_queue on;
cache_purge_queue_size        2048;
cache_purge_batch_size        20;
cache_purge_throttle_ms       10ms;
```

Una cola mayor absorbe ráfagas, pero un ritmo sostenido de llegada superior al de finalización la llena. Estime margen adicional con `max(0, arrival_rate - completion_rate) * burst_seconds` tareas, usando tareas/s tras deduplicar. Reserve margen para duraciones desiguales y trabajo acumulado. Esperar admisión añade peticiones/conexiones abiertas; incluya memoria y FDs cuando se sature el almacenamiento.

<a id="memory-sizing"></a>

### Dimensionamiento de memoria

El tamaño de zona se calcula a partir de estructuras nativas:

```text
Q = cache_purge_queue_size; P = native page size
I = sizeof(ngx_http_cache_purge_queue_item_t)
H = sizeof(ngx_http_cache_purge_queue_t)
A = max(ngx_cacheline_size, 64)
R = align(sizeof(ngx_http_cache_purge_stats_t), A)
S = 2 * (I + 2 * (512 + 1))
M = sum over cache paths of
    2 * (sizeof(ngx_http_cache_purge_path_t) + path_length + 1
         + A + R * NGX_MAX_PROCESSES)
zone_bytes = max(8 * P, align(H + Q * S + M, P))
```

| Componente | Memoria reservada o usada |
|---|---|
| Reserva de tareas | `Q * S`, incluyendo redondeo slab y nombres de clave/pool embebidos |
| Métricas de una ruta | `R * NGX_MAX_PROCESSES`, más alineación; 192 KiB con paso de 192 bytes y 1024 slots |
| Control de cola | `H`, incluidos propietarios de proceso y arrays de épocas |
| Reserva de rutas | `M`, incluidos nombres, raíces rbtree, alineación y arrays de métricas |
| Zona mínima | Ocho páginas nativas |

Para el diseño LP64 medido (`I=184`, `H=20576`, registro de ruta de 104 bytes y métricas de 144), línea de caché de 64 bytes, páginas de 4 KiB y una ruta de 20 bytes, resulta:

| Capacidad | Bytes de zona | MiB de zona |
|---:|---:|---:|
| 512 | 1654784 | 1.58 |
| 2048 | 5373952 | 5.12 |
| 8192 | 20242432 | 19.30 |

Cada tarea usa `I + index_bytes + 1 + pool_name_bytes` antes del redondeo slab. El índice embebido contiene una marca de acción de un byte y la clave heredada o el nombre del espacio para generaciones. `purge_all` heredado guarda solo la marca. Capacidad incluye asignaciones pendientes y activas juntas. Tamaños nativos, línea de caché, `NGX_MAX_PROCESSES` y rutas determinan el resultado; Windows y 32 bits difieren. La protección de reload añade SHM; puede fallar la asignación antes del límite de tareas.

La memoria de proceso es aparte. Cada recorrido activo usa buffer fijo de clave, buffer reutilizable de ruta y frame fijo por directorio abierto. Los frames guardan longitudes de prefijo sin copiar ancestros: espacio `O(depth + longest_path)`, independiente de archivos. Streams de directorio añaden buffers de plataforma. Peticiones en espera mantienen pequeño contexto de temporizador/limpieza sin cursor. Pilas y pools nativos tienen costes separados.

El espacio de nombres tiene tamaño SHM propio. Un explorador REFRESH usa buffer/contexto LP64 fijo de 283864 bytes (32 entradas), más frames y hasta 32 subpeticiones en su pool HTTP. Terminar página libera la petición; continuar inicia otra. Los demás solicitantes en espera no reservan candidatos.

<a id="throughput-and-latency"></a>

### Rendimiento y latencia

Para un worker continuamente ocupado, una aproximación útil es:

```text
B = tasks completed in a batch
T = throttle delay in milliseconds
D = elapsed batch processing time in milliseconds, including slice waits
rate_per_worker ~= 1000 * B / (D + T) tasks/s
```

Omitir `D` da el techo de planificación `1000 * B / T`: 1000 tareas/s por worker por defecto. No es tasa de borrado ni medición. Diez tareas que suman 200 ms y pausa de 10 ms dan unas 47,6 tareas/s. Workers comparten almacenamiento: multiplicar por su número no garantiza rendimiento. Un worker inactivo puede tardar `10 * T`, más retraso del bucle, en buscar trabajo.

Reduzca el lote o aumente la pausa para reducir trabajo entre descansos. Use el pool opcional para menor latencia del worker durante E/S. Ningún ajuste acota una syscall ni divide una tarea con hilo en lotes.

---

<a id="monitoring-and-debugging"></a>

## Monitorización y depuración

El [endpoint de estado](DIRECTIVES.es.md#cache_purge_queue_status) muestra pendientes, activos, esperas, duplicados, resultados de borrado y HIT/MISS. `202 Accepted` confirma admisión/agrupación, no borrado ni invalidación lógica inmediata. Observe latencia junto con edad de cola y contención del almacenamiento.

Configure `cache_purge_traffic_class` en el contexto `http`. La variable se actualiza en la fase log, por lo que las variables upstream no cacheables como `$upstream_http_*` se evalúan después de recibir las cabeceras de respuesta. El desglose aparece en `responses.by_class`; los valores sin coincidencia solo incrementan los totales. La zona SHM conserva tres slots de clase entre reloads. Se rechaza un reload que necesite un cuarto nombre nuevo y `nginx -t` no detecta ese límite. Consulte [cache_purge_traffic_class](DIRECTIVES.es.md#cache_purge_traffic_class).

| Nivel | Condición |
|---|---|
| `warn` | Clave demasiado larga, pool retirado o ajuste limitado |
| `error` | Acceso denegado, fallo de búsqueda/perfil REFRESH, reintentos agotados; fallo de pool nativo o lectura Windows |
| `crit` | Fallo de apertura/stat/borrado o directorio; lectura POSIX nativa |
| `alert` | Fallo de cierre de archivo; master y workers con el mismo UID (`same-uid`); un marcador de época que no puede hacerse duradero; ninguna época segura (caché desactivada); una instantánea que no cabe en la zona compartida; watchdog no disponible |
| `emerg` | Configuración inválida, SHM incompatible, redimensionamiento o fallo de reserva de metadatos en el reload; una máscara de señal no restaurable, seguida de `exit(2)`. Persistencia del espacio de nombres: un marcador dirty que no puede crearse, sincronizarse o reemplazarse, o un marcador de época que no puede crearse; un paso de reversión que falla al deshacer un arranque abortado; dos espacios de nombres que resuelven al mismo directorio de estado o usan el mismo inodo de bloqueo; un reload que no encuentra un estado compartido utilizable o encuentra una identidad de espacio de nombres cambiada |
| `debug` | Contexto adicional de petición y recorrido |

Diagnósticos de persistencia del espacio de nombres (todos con el prefijo `ngx_cache_purge: `; los mensajes a nivel de espacio de nombres incluyen además su nombre):

| Tema del mensaje | Nivel | Significado |
|---|---|---|
| `master and worker processes run as the same user` | `alert` | Ejecución sin persistencia mientras el registro de linaje pueda revocarse, `same-uid`; en caso contrario sigue el alert `no safe cache epoch` y la caché se desactiva con la misma causa |
| `cannot create state directory`, `cannot open state path`, `must be owned by the user running the nginx master`, `cannot restrict the state directory` | `warn` | Ejecución sin persistencia, `state-directory`; corrija propietario y modo y reinicie |
| `no fork-safe open-file-description lock backend`, `cannot open namespace lock`, `namespace lock file is not a regular file` | `warn` | Ejecución sin persistencia, `state-lock` |
| `is locked by another live nginx master` | `warn` | Caché desactivada, `lock-contention`; no se admite un segundo master |
| `the parent directory of the state path must be owned by the user running the nginx master` | `warn` | Caché desactivada, `parent-directory` |
| `cannot precommit a running restore lease` | `alert` | Caché desactivada, `control-directory` |
| `cannot create a running marker`, `cannot sync the running marker`, `cannot replace` | `emerg` | El marcador dirty no pudo crearse ni hacerse duradero; la caché del espacio de nombres está desactivada (`state-directory`) y sigue el alert `no safe cache epoch` |
| `cannot create a new epoch` | `emerg` | Un marcador de época no pudo crearse (error de E/S); la ejecución queda degradada (`state-directory`) o, cuando el registro de linaje no puede revocarse, desactivada |
| `no safe cache epoch can be established` | `alert` | Caché desactivada: `no-entropy` si el CSPRNG del sistema operativo no está disponible; en caso contrario el estado persistido no es utilizable (un marcador que no pudo hacerse duradero, un directorio padre o de control no fiable, o un resultado degradado cuyo registro de linaje no pudo revocarse); reinicie tras corregir la causa |
| `resolve to the same state directory`, `use the same lock inode` | `emerg` | Dos espacios de nombres remiten al mismo directorio o al mismo inodo de bloqueo; todo el arranque se aborta con una reversión |
| `has no shared state`, `has no initialized shared state`, `has no active master persistence registry`, `changes state path`, `has shared state version`, `cache purge namespace zone identity changed` | `emerg` | Un reload no encontró un estado compartido utilizable o encontró una identidad de espacio de nombres cambiada; hace falta un reinicio completo |
| `cannot restore state directory mode during rollback`, `cannot remove new state directory` | `emerg` | Un paso de reversión falló al deshacer un arranque abortado; revise el directorio de estado antes de reiniciar |
| `refusing to restore the persisted state` | `warn` | Arranque en frío con una época nueva; el mensaje nombra el lease, el linaje o el contrato de formato que falló y el restablecimiento por el operador |
| `was not shut down cleanly; rotating its epoch` | `warn` | Marcador dirty encontrado; arranque en frío |
| `running non-persistent for this run` | `warn` | Modo degradado con el motivo; la invalidación sigue funcionando en memoria, pero para el espacio de nombres ya no se escribe ninguna instantánea temprana ni final y el siguiente arranque es en frío |
| `is draining for a shutdown snapshot; the invalidation is rejected`, `nginx is shutting down; the purge request is rejected` | `warn` | Un PURGE/REFRESH tardío durante el apagado fue rechazado |
| `refusing to publish a clean snapshot because a generation mutation is unfinished` | `error` | El marcador dirty se conserva; el siguiente arranque rota |
| `the early shutdown snapshot attempt budget is exhausted` | `warn` | La instantánea final reintenta una vez |
| `cannot restore the master signal mask ... exits now` | `emerg` | El proceso sale con estado 2; corrija el entorno que hizo fallar a `pthread_sigmask` |
| `runs with its cache disabled; the purge request is refused` | `warn` | PURGE/REFRESH respondió `500 cache_unavailable` |

Los diagnósticos usan funciones nativas NGINX y empiezan por `ngx_cache_purge: `. NGINX aporta nivel, tiempo, IDs de proceso/hilo, errno y contexto de petición/configuración. Los errores de archivos indican operación real y ruta entre comillas; namespace y REFRESH identifican objeto y motivo del rechazo. Use un analizador estándar de error log y filtre el prefijo.

La depuración usa `NGX_LOG_DEBUG_HTTP` y requiere tanto compilación `--with-debug` como `error_log /var/log/nginx/error.log debug;`.

La presión de cola se representa mediante métricas de espera, no avisos por reintento. Un archivo desaparecido es una carrera esperada sin diagnóstico del módulo. Los auxiliares nativos, incluido parser, asignador, E/S y pools, conservan su formato; examine el log completo al investigar fallos.

```bash
tail -f /var/log/nginx/error.log | grep 'ngx_cache_purge:'
```

Consulte [pruebas de log](../../t/TESTING.md#logging-contracts) para los diagnósticos comprobados.

---

<a id="troubleshooting"></a>

## Resolución de problemas

| Síntoma | Comprobación o ajuste |
|---|---|
| Latencia del worker en recorridos grandes | Active cola y pool opcional para E/S. Exactas/Vary y operaciones sin cola siguen síncronas. |
| Crecen las esperas de admisión | Revise llegadas, edad de cola, pool y disco. Más capacidad absorbe ráfagas; redimensionar exige reinicio. |
| iowait elevado | Reduzca `cache_purge_batch_size`, aumente `cache_purge_throttle_ms` y limite purgas entrantes. |
| Vaciado lento | Mida duración y contención antes de aumentar lote o reducir pausa. |
| El cliente espera los antiguos `412`/`404` | Elimine `cache_purge_legacy_status`; procese `200` con `Cache-Purge-Code: no_match`. |
| Quedan variantes Vary | Active `cache_purge_vary_aware`; revise resultado principal y límite de 511 bytes. |
| Trabajo aceptado parece incompleto | Revise activos, recuperación y errores. `202` no confirma finalización; posible corrupción SHM exige reinicio. |
| El estado muestra `persistence: "degraded"`, `degraded_reason: "same-uid"` | El master y sus workers comparten un UID. Ejecute los workers como otro usuario (`user ...;` bajo un master root) y reinicie; un reload no reevalúa. Hasta entonces la invalidación funciona en memoria y cada reinicio es en frío. Este modo degradado solo existe mientras el directorio padre del directorio de estado sea privado del master; con la misma causa y `persistence: "disabled"`, el registro de linaje no pudo revocarse y la caché está apagada en su lugar. |
| `degraded_reason: "state-directory"` | Compruebe que el directorio de estado existe, es un directorio, pertenece al usuario del master y no es escribible por grupo ni por otros (`chown`, `chmod 0700`), y luego reinicie. |
| `degraded_reason: "state-lock"` | La plataforma no tiene backend de bloqueo OFD, o `.lock` no es un archivo normal propiedad del master con un único enlace y modo `0600`. La persistencia necesita Linux. |
| `degraded_reason: "watchdog"` | El watchdog de apagado no pudo crearse o reiniciarse, así que el espacio de nombres quedó degradado para esta ejecución. Ya no se escribe para él ninguna instantánea temprana ni final: el registro de linaje queda envenenado, el siguiente arranque es en frío y la invalidación sigue funcionando en memoria. Compruebe el `alert` anterior por errores de `pthread_create`, `pthread_atfork` o de máscara de señal. |
| `persistence: "disabled"`, cada petición es un fallo de caché en el origen | Lea `degraded_reason`: `no-entropy` (aleatoriedad del sistema operativo), `lock-contention` (un segundo master vivo), `parent-directory` (corrija el padre del directorio de estado), `control-directory` (corrija `/var/lib/ngx-cache-purge` y su padre), `state-directory` (un marcador no pudo hacerse duradero), o `same-uid` y `watchdog`: la ejecución iba a quedar degradada, pero el registro de linaje no pudo revocarse porque el directorio padre del directorio de estado no es privado del master o el registro no pudo escribirse, así que la caché se desactivó en su lugar. Corrija la causa y ese directorio padre y reinicie; nada reactiva la caché en tiempo de ejecución. |
| Todo es un fallo de caché tras un reinicio | Esperado tras un arranque en frío: un apagado sucio, una instantánea fallida o no fiable, o una ejecución degradada previa rota la época. Compruebe en el registro `was not shut down cleanly` o `refusing to restore`, y en la respuesta de estado un modo degradado. |
| `committed_serial` va por detrás de `serial` o `mutation_in_progress: true` en la respuesta de estado | En un espacio de nombres activo (sin campo `persistence`) hay una mutación en curso; los tres campos desaparecen en cuanto se confirma. Si persisten, un worker murió entre los pasos de la mutación: cada instantánea se niega a publicarse limpia y el siguiente arranque rota la época. Una entrada `degraded` o `disabled` lleva siempre los tres campos, incluso con estos valores sanos: su mera presencia no significa nada ahí; solo significan algo `committed_serial` por debajo de `serial` o `mutation_in_progress: true`. |
| El apagado final registra `refusing to publish a clean snapshot because a generation mutation is unfinished` | El marcador dirty se conserva y el siguiente arranque rota la época; no hace falta ninguna acción más allá de la carga del origen de un arranque en frío. `poisoned` solo se fija con esa instantánea final, cuando los workers ya no están, así que una respuesta de estado normalmente no puede mostrar `poisoned: true`; no lo busque ahí. |
| PURGE o REFRESH no obtiene respuesta durante un apagado | Esperado: una vez iniciada la instantánea temprana, las invalidaciones se rechazan y se registran. Reintente tras el reinicio. |
| PURGE o REFRESH devuelve `500 cache_unavailable` | La caché del espacio de nombres está desactivada; véase la fila `persistence: "disabled"`. |

---

<a id="temporary-directories"></a>

## Directorios temporales

Los recorridos omiten temporales configurados bajo la raíz mediante comparación de componentes completos. Nombres como `proxy_temp` no se reservan sin configuración correspondiente. Solo se borran candidatos regulares cuyo nombre tenga exactamente 32 caracteres hexadecimales. Temporales numéricos o con sufijo se omiten, también con `use_temp_path=off`.

Cada recorrido valida versión nativa, offsets, marcador `KEY: ` completo, CRC32 y hash de clave/variante del nombre, con límite fijo de clave de 8192 bytes. Se omiten archivos malformados, truncados, de otra versión o incoherentes incluso en purge-all. Se aceptan longitudes ETag/Vary iguales al máximo nativo. Validar formato no autentica archivos maliciosos.

La raíz configurada puede ser symlink o junction Windows. Se omiten symlinks/reparse points descendientes. En POSIX con detección completa de funciones relativas a descriptor, hijos usan `ngx_openat_file`/`ngx_file_at_info` nativos con no-follow; se borra respecto al padre abierto. Evita redirección por sustituir un symlink descendiente, pero no protege contra mover un directorio ya abierto. Windows y Unix antiguos usan rutas completas y comprobaciones de enlaces, conservando carrera de sustitución. Búsqueda/borrado exacto heredado también usa rutas completas. Mantenga raíces privadas sin escritores no confiables.

Escriba rutas canónicas consistentemente: la comparación no resuelve alias de symlink, montaje ni Unicode. Las tareas conservan su protección; un duplicado nuevo actualiza pendientes o próxima repetición. La pasada activa conserva la anterior; no es la unión de generaciones vivas de workers. No cambie el uso de rutas con tareas afectadas pendientes o activas.

---

<a id="testing"></a>

## Pruebas

El [mapa de cobertura](../TEST_COVERAGE.md) (en inglés) distingue los casos probados de los pendientes.

Compile y ejecute la suite completa en Docker:

```sh
make test-all
NGINX_VERSION=1.31.10 make test-all
```

Desde `t/`, siguen disponibles los servicios Compose existentes:

```sh
docker-compose -f docker-compose.test.yml build nginx-test
docker-compose -f docker-compose.test.yml run --rm nginx-test

docker-compose -f docker-compose.test.yml run --rm test-basic
docker-compose -f docker-compose.test.yml run --rm test-queue
docker-compose -f docker-compose.test.yml run --rm test-config
docker-compose -f docker-compose.test.yml run --rm test-memory
docker-compose -f docker-compose.test.yml run --rm test-performance
docker-compose -f docker-compose.test.yml run --rm test-native
docker-compose -f docker-compose.test.yml run --rm test-runtime
```

Con el plugin Compose use `docker compose` en lugar de `docker-compose`; los Makefiles detectan ambos. `nginx-test` y `make test-all` ejecutan las siete suites `t/*.t` mediante el mismo `prove` que CI. La imagen de integración incluye auxiliares/diseños nativos y ejecución con pool. Las compilaciones estrictas sin hilos prueban ejecución incremental. Cualquier prueba fallida hace fallar el comando.

Consulte [`t/TESTING.md`](../../t/TESTING.md) para compilaciones estrictas, sanitizadores, Valgrind, plataformas e informes. Todos los trabajos GitHub están definidos en `build-test-release.yml`.

<a id="security"></a>

## Seguridad

- Restrinja los endpoints PURGE con directivas `allow` / `deny` o una capa de autenticación en el upstream. Nunca los exponga públicamente.
- Configure `cache_purge_queue_size` según el tráfico para limitar el consumo de memoria compartida durante ráfagas de solicitudes.
- Considere combinar las locations de purge con `limit_req` para limitar las solicitudes PURGE independientemente del tráfico normal.
- Modo de generación: el directorio de estado debe pertenecer al usuario que ejecuta el master de nginx y no debe ser escribible por su grupo ni por otros, y la persistencia requiere usuarios distintos para master y workers en Linux. Una violación, un despliegue con el mismo UID, un segundo master vivo o un CSPRNG del sistema operativo ausente degrada o desactiva el espacio de nombres con un estado y un registro visibles en lugar de detener nginx; véase el [modelo de confianza](#trust-model) y la [tabla de motivos](DIRECTIVES.es.md#namespace-degraded-and-disabled-modes). Mantenga la ruta de control, la ruta de estado y cada antecesor sin ser escribibles por un atacante durante la vida de la caché, y [restablezca el estado](MIGRATION.es.md#resetting-and-recovering-namespace-state) tras cualquier violación: el módulo rechaza las rutas que actualmente no son de confianza pero no puede detectar una reversión histórica.
- Modo de generación: cada selector PURGE distinto puede añadir reglas y un selector puede medir hasta 8096 bytes. Agotar `cache_purge_namespace` reinicia el espacio de nombres, invalida todas sus entradas y devuelve `507`. Restrinja quién puede enviar PURGE y REFRESH, y genere una alerta si aumenta el contador `full` de la respuesta de estado.

