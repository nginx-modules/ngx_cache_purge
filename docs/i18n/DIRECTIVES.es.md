[ngx_cache_purge](README.es.md)

<a id="directives"></a>

# Directivas

<a id="proxy_cache_purge"></a>

## `proxy_cache_purge`

```
Syntax:  proxy_cache_purge on | off;
         proxy_cache_purge <method> [purge_all] from all | <cidr> ...;
         proxy_cache_purge <zone> "<key_expression>";
Default: off
Context: http, server, location
```

**Forma integrada** (`from …`) — intercepta el método indicado en un location proxy y purga su entrada. `on` abrevia `PURGE`; `off` desactiva la purga. Restrinja mediante CIDR o permita todos con `from all`. `purge_all` antes de `from` vacía la zona completa sin depender de la URI.

**Location separado** (zona y clave) — solo se permite en un location de purga, normalmente una regex que captura la clave. Busca la zona por nombre y purga la expresión de clave compilada. Incompatible con `proxy_cache` y `proxy_pass` en el mismo location.

<a id="fastcgi_cache_purge"></a>

## `fastcgi_cache_purge`

```
Syntax:  fastcgi_cache_purge on | off;
         fastcgi_cache_purge <method> [purge_all] from all | <cidr> ...;
         fastcgi_cache_purge <zone> "<key_expression>";
Default: off
Context: http, server, location
```

Equivale a `proxy_cache_purge` para zonas FastCGI configuradas mediante `fastcgi_cache` / `fastcgi_cache_path`.

<a id="scgi_cache_purge"></a>

## `scgi_cache_purge`

```
Syntax:  scgi_cache_purge on | off;
         scgi_cache_purge <method> [purge_all] from all | <cidr> ...;
         scgi_cache_purge <zone> "<key_expression>";
Default: off
Context: http, server, location
```

Equivale a `proxy_cache_purge` para zonas SCGI configuradas mediante `scgi_cache` / `scgi_cache_path`.

<a id="uwsgi_cache_purge"></a>

## `uwsgi_cache_purge`

```
Syntax:  uwsgi_cache_purge on | off;
         uwsgi_cache_purge <method> [purge_all] from all | <cidr> ...;
         uwsgi_cache_purge <zone> "<key_expression>";
Default: off
Context: http, server, location
```

Equivale a `proxy_cache_purge` para zonas uWSGI configuradas mediante `uwsgi_cache` / `uwsgi_cache_path`.

<a id="cache_purge_response_type"></a>

## `cache_purge_response_type`

```
Syntax:  cache_purge_response_type json | html | xml | text | none;
Default: json
Context: http, server, location
```

Selecciona el formato de las respuestas PURGE satisfactorias; JSON es el predeterminado. `Cache-Purge-Code` coincide con el código del cuerpo. Las respuestas del módulo incluyen `Cache-Control: no-store`; los errores usan `application/problem+json` según RFC 9457. Las claves de texto se escapan; las binarias se codifican en Base64 con una indicación de codificación.

`none` omite el cuerpo PURGE: éxito completado devuelve `204`, trabajo en segundo plano aceptado conserva `202` y errores conservan 4xx/5xx. Estado y REFRESH mantienen JSON estructurado. Consulte el [contrato HTTP](../HTTP_RESPONSES.md) para los códigos, campos y límites.

<a id="cache_purge_background_queue"></a>

## `cache_purge_background_queue`

```
Syntax:  cache_purge_background_queue on | off;
Default: off
Context: http
```

Activa procesamiento diferido de comodines y `purge_all`. Devuelve `202 Accepted` tras encolar o agrupar con una tarea idéntica pendiente o activa. No afecta las claves exactas.

Controla el comportamiento heredado de comodines/purga completa. Una vinculación `cache_purge_key` siempre usa borrado diferido y respuestas lógicas `200`, incluso con esta opción desactivada.

Si falta capacidad o memoria para la tarea, la petición permanece abierta hasta su admisión, sin recorrer directorios. Un duplicado pendiente/activo puede aceptarse con la cola llena. Fallar al reservar el pequeño estado de espera devuelve `500`. La limpieza por desconexión cancela el temporizador y libera el contador de espera.

Para este indicador y `cache_purge_vary_aware` prevalece el último valor declarado. Se rechazan valores inválidos. `cache_purge_legacy_status` está obsoleto y se ignora. Hilos y ciclo de vida: [modelo de ejecución](../ARCHITECTURE.md#execution-model).

<a id="cache_purge_queue_size"></a>

## `cache_purge_queue_size`

```
Syntax:  cache_purge_queue_size <number>;
Default: 1024
Minimum: 1
Context: http
```

Máximo de tareas sin finalizar entre todas las rutas. Pendientes y asignadas consumen capacidad. Duplicados reutilizan una asignación; una repetición conserva memoria y plaza. Las tareas distintas esperan una plaza libre.

La zona compartida se crea al configurar trabajo de fondo o endpoint de estado. Cambiar capacidad exige reinicio aunque el tamaño redondeado no cambie. Reload rechaza redimensionar para preservar trabajo aceptado. Añadir raíces también puede exigir memoria y reinicio. Drene previamente las tareas pendientes/activas que deban finalizar.

Declarar un espacio de nombres también crea la cola.

La zona incluye tareas, metadatos de rutas y métricas alineadas de workers. Depende de la compilación y las rutas; consulte [dimensionamiento de memoria](../OPERATIONS.md#memory-sizing).

<a id="cache_purge_thread_pool"></a>

## `cache_purge_thread_pool`

```
Syntax:  cache_purge_thread_pool <name>;
Default: default
Context: http, server, location
```

Selecciona el ejecutor de las tareas de fondo aceptadas, con herencia normal. Ejemplo:

```nginx
thread_pool purge_io threads=2 max_queue=128;
http {
    cache_purge_background_queue on;
    cache_purge_thread_pool purge_io;
}
```

NGINX valida pools y entrega finalización mediante el evento nativo; no se copian diseños privados ni colas de finalización. Con hilos, los nombres personalizados deben existir. Sin hilos o en Windows, se acepta la directiva y se usan pasos acotados del bucle. Un pool lleno retrasa la ejecución sin devolver E/S al bucle. Pools dedicados añaden pilas y cambios de contexto.

<a id="cache_purge_batch_size"></a>

## `cache_purge_batch_size`

```
Syntax:  cache_purge_batch_size <number>;
Default: 10
Minimum: 1
Maximum: 64
Context: http
```

Máximo de tareas por worker entre pausas. El avance se conserva entre pasos y finalizaciones de hilos. Cola vacía termina el lote. Valores superiores a 64 se limitan con aviso; cero se rechaza.

Controla tareas, no archivos ni duración del callback. Valores menores introducen más pausas entre tareas, sin interrumpir un recorrido activo en hilo. Ajuste junto con `cache_purge_throttle_ms` para regular el disco.

<a id="cache_purge_throttle_ms"></a>

## `cache_purge_throttle_ms`

```
Syntax:  cache_purge_throttle_ms <time>;
Default: 10ms
Minimum: 1ms
Context: http
```

Pausa entre lotes. Acepta `10ms`, `500ms`, `1s` y compuestos entre comillas como `"2s 500ms"`. Un entero sin unidad significa milisegundos: `10` y `10ms` equivalen. La ausencia de unidad genera aviso; especificarla lo evita.

Un worker inactivo vuelve a comprobar tras diez veces ese intervalo. Pasos incompletos y mutex ocupado usan temporizadores de 1 ms. Son intervalos mínimos de planificación, no plazos. Se rechazan cero y valores fuera del rango seguro de la plataforma.

Admisión, presión del pool y reintentos diferidos usan sondeo de 10 ms.

<a id="cache_purge_queue_status"></a>

## `cache_purge_queue_status`

```
Syntax:  cache_purge_queue_status <cache_path>;
Default: not configured
Context: location
```

Sirve una instantánea JSON GET/HEAD con `Cache-Control: no-store`. La ruta debe identificar una raíz configurada; una desconocida impide cargar la configuración incluso sin trabajo de fondo. Restrinja acceso al endpoint:

```nginx
location = /cache_purge_queue_status {
    allow 127.0.0.1;
    deny  all;
    cache_purge_queue_status /var/cache/nginx;
}
```

```json
{
  "code": "status",
  "queue": { "size": 0, "running": 0, "max_size": 1024, "wait_time": 0, "full": false },
  "cache": {
    "pending": { "total": 0, "full": 0 },
    "active": 0,
    "requests": { "overflow": 0, "deduplicated": 0, "waiting": 0 },
    "files": { "deleted": 0, "errors": 0, "bytes": 0 },
    "logical": { "invalidations": 0 },
    "cleanup": { "scan_errors": 0, "retries": 0, "exhausted": 0 },
    "responses": { "hit": 0, "miss": 0, "hit_ratio": 0.000000 }
  }
}
```

`queue` describe la cola compartida entre todas las rutas:

| Campo | Tipo / unidad | Significado |
|---|---|---|
| `size` | Entero / tareas | Tareas esperando worker |
| `running` | Entero / tareas | Asignadas, incluidas las que esperan pool |
| `max_size` | Entero / tareas | Capacidad conjunta de pendientes y asignadas |
| `wait_time` | Entero / milisegundos | Edad de la pendiente más antigua; cero si vacía |
| `full` | Booleano | La muestra de pendientes más asignadas alcanza la capacidad |

`cache` describe la raíz seleccionada por este location:

| Campo | Tipo / unidad | Significado |
|---|---|---|
| `pending.total` | Entero / tareas | Pendientes de esta caché |
| `pending.full` | Entero / tareas | `purge_all` pendientes, incluidas en `pending.total` |
| `active` | Entero / tareas | Asignadas hasta terminar la contabilización |
| `requests.overflow` | Entero / peticiones | Peticiones que esperaron admisión, incluso por bloqueo/asignación |
| `requests.deduplicated` | Entero / peticiones | Agrupadas con trabajo pendiente o activo |
| `requests.waiting` | Entero / peticiones | Esperas actuales de admisión para esta caché |
| `files.deleted` | Entero / archivos | Borrados de fondo correctos comunicados al acabar la pasada |
| `files.errors` | Entero / errores | Fallos de borrado, excepto archivo ya ausente |
| `files.bytes` | Entero / bytes | Tamaño lógico estimado de archivos borrados |
| `responses.hit`, `responses.miss` | Entero / peticiones principales | Decisiones HIT/MISS nativas observadas en fase de log |
| `responses.hit_ratio` | Número / 0..1 | HIT / (HIT + MISS), o cero sin observaciones |
| `responses.by_class.<name>.hit`, `.miss` | Entero / peticiones principales | Decisiones HIT/MISS de las peticiones clasificadas como `<name>`; subconjunto de los totales |
| `responses.by_class.<name>.hit_ratio` | Número / 0..1 | HIT / (HIT + MISS) de esa clase, o cero sin observaciones |
| `logical.invalidations` | Entero / decisiones | Invalidaciones publicadas, incluidos duplicados y REFRESH |
| `cleanup.scan_errors` | Entero / errores | Fallos de metadatos/apertura/lectura/cierre/asignación de fondo |
| `cleanup.retries` | Entero / pasadas | Pasadas adicionales por fallo de limpieza |
| `cleanup.exhausted` | Entero / tareas | Tareas retiradas tras tres reintentos fallidos |

`namespaces` incluye las entradas `cache_purge_namespace` configuradas, con independencia del caché elegido por esta location: todas las rutas de un espacio de nombres comparten su estado de generaciones. Cada entrada se copia bajo el bloqueo de su espacio de nombres. Las entradas se leen por separado; la lista no es una instantánea global.

| Campo | Tipo / unidad | Significado |
|---|---|---|
| `name` | Cadena | Nombre del espacio de nombres en el prefijo de clave `p4:<name>:` |
| `epoch` | Cadena / 10 dígitos | Época del estado actual del espacio de nombres; se conserva tras un reinicio limpio y de confianza y rota en caso contrario |
| `baseline` | Cadena / 16 dígitos hexadecimales en minúsculas | Generación de las claves que ninguna regla ha elevado; una invalidación de todo el espacio la fija en `serial` |
| `serial` | Cadena / 16 dígitos hexadecimales en minúsculas | Número de secuencia que empieza en 1 y aumenta con cada invalidación publicada en esta época |
| `committed_serial` | Cadena / 16 dígitos hexadecimales en minúsculas | En un espacio de nombres activo solo aparece cuando la evidencia es «ruidosa», y en una entrada degradada o desactivada aparece siempre (ver abajo): número de secuencia de la última invalidación confirmada por completo; una instantánea se niega a publicarse limpia mientras este valor vaya por detrás de `serial` o haya una mutación en curso, de modo que una mutación interrumpida nunca queda detrás de un lease limpio |
| `mutation_in_progress` | Booleano | En un espacio de nombres activo solo aparece cuando la evidencia es «ruidosa», y en una entrada degradada o desactivada aparece siempre (ver abajo): `true` mientras una invalidación está entre sus pasos de mutación duraderos; el espacio de nombres sigue sirviendo, pero ninguna instantánea puede publicarse limpia hasta que la mutación se confirme |
| `poisoned` | Booleano | En un espacio de nombres activo solo aparece cuando la evidencia es «ruidosa», y en una entrada degradada o desactivada aparece siempre (ver abajo): `true` en cuanto la instantánea final de apagado observó una mutación sin terminar (un mutador muerto): toda instantánea de esta ejecución se niega a publicarse limpia y el siguiente inicio rota en lugar de restaurar |
| `full` | Entero / eventos | Fallos de asignación de reglas que reiniciaron este espacio de nombres; distinto de cero significa que `cache_purge_namespace` se agotó |
| `rules` | Booleano | `true` mientras hay una invalidación exacta o de prefijo activa, hasta la siguiente invalidación de todo el espacio (la presión de memoria compartida también puede ampliar una invalidación a todo el espacio) |
| `persistence` | Cadena | Solo aparece cuando la ejecución no es totalmente persistente: `degraded` se ejecuta sin persistencia (época en memoria), `disabled` se ejecuta con la caché desactivada y pasa cada petición al origen |
| `degraded_reason` | Cadena | Aparece con `persistence`: `same-uid` (el master y los workers comparten un UID; sin persistencia solo mientras el registro de linaje pueda revocarse, en caso contrario la caché está desactivada), `state-directory` (el directorio de estado, un marcador dirty o un marcador de época no pudieron crearse, verificarse o probarse duraderos), `state-lock` (no hay backend de bloqueo OFD, o el fichero de bloqueo no es un fichero regular de confianza), `lock-contention` (otro master vivo retiene el bloqueo; la caché está desactivada), `snapshot-io` (falló una asignación de memoria mientras se analizaba en memoria una instantánea que había pasado las comprobaciones de lease y linaje), `no-entropy` (el CSPRNG del sistema operativo no estaba disponible; la caché está desactivada), `watchdog` (no se pudo crear o reiniciar el watchdog de apagado; en esta ejecución no se escribe ninguna instantánea), `parent-directory` (el directorio padre del registro de linaje no es privado del master; la caché está desactivada), `control-directory` (no se pudo publicar un lease de restauración en ejecución en el directorio de control; la caché está desactivada). Véase [modos degradado y desactivado](#namespace-degraded-and-disabled-modes) |

Los tres campos de evidencia de mutación solo los omite un espacio de nombres activo mientras se limitarían a repetir el valor por defecto sano (un espacio de nombres totalmente confirmado); aparecen en cuanto uno es `true`, hay una mutación en curso o `committed_serial` va por detrás de `serial`. Toda entrada `degraded` o `disabled` lleva los tres, junto con `persistence` y `degraded_reason`, incluso con sus valores sanos, así que su mera presencia no significa nada en una entrada así. `baseline` y `serial` tienen el mismo ancho fijo que la generación de una clave y se comparan como cadenas. `namespaces_complete` es `false` cuando la lista se recorta para caber en la respuesta. Las entradas devueltas siguen siendo utilizables; un espacio de nombres ausente se considera desconocido. Véase [lectura de archivos de caché en modo de generaciones](OPERATIONS.es.md#reading-cache-files).

`pending.full` cuenta purgas completas. El comodín de clave `*` es otro tipo de operación. `active` incluye espera por pool; se excluye de `queue.size` y `pending.total`, pero ocupa capacidad.

En un barrido agrupado, `pending.full` refleja la clasificación de la primera tarea aceptada. Exploraciones/probes REFRESH no cuentan en profundidad de cola PURGE ni errores de borrado. Rotar un reintento diferido puede hacer que `wait_time` muestre la edad de la cabeza muestreada y no la máxima.

Los contadores tienen un escritor del bucle por slot de proceso; inicio y separación se alinean a línea de caché. Los hilos devuelven resultados por eventos. El lector no toma mutex ni ejecuta atomic fetch-add, tampoco con incremento cero. En 64 bits usa cargas/almacenamientos volatile alineados normales; en 32 bits, comprobaciones acotadas de secuencia protegen lecturas de 64 bits y pueden omitir un segmento ocupado. Las cifras son aproximadas, no una transacción entre workers. La admisión utiliza estado de control bloqueado, nunca métricas.

Los acumuladores saturan en el máximo unsigned de 64 bits, sobreviven a reload y se reinician al arrancar. El indicador de espera sigue la limpieza de peticiones. Se excluyen operaciones síncronas y borrados del cache manager. Bytes estiman longitudes, no bloques ni espacio liberado: lectores abiertos y escrituras concurrentes influyen. Se cuentan resultados parciales; pueden faltar los de workers caídos. No son un registro de auditoría.

HIT/MISS solo cuenta peticiones principales con decisión de caché nativa. Se excluyen upstream ausente, estado cero, BYPASS, EXPIRED, STALE, UPDATING y REVALIDATED. Las peticiones normalmente no cacheadas no se convierten en MISS. La monitorización sola puede crear SHM sin purga de fondo. En 32 bits, la edad cubre menos de unos 24,9 días; una diferencia de reloj con signo negativa se informa como cero.

## `cache_purge_traffic_class`

```
Syntax:  cache_purge_traffic_class $variable name [name [name]];
Default: not configured
Context: http
```

Divide los contadores `responses.hit` y `responses.miss` por clase de tráfico. La variable se actualiza y lee en la fase log para cada petición principal contabilizada; esto también permite usar variables no cacheables como `$upstream_http_*` después de recibir las cabeceras del upstream. La clasificación puede basarse en `map`, `geo`, una cabecera o la dirección del cliente.

Los valores que no coinciden solo se suman a los totales. Por tanto, los contadores por clase son subconjuntos de `responses.hit` y `responses.miss`. La coincidencia es exacta y distingue mayúsculas; solo se cuentan peticiones principales con una decisión nativa HIT o MISS.

El primer parámetro debe ser una variable simple (`$variable` o `${variable}`). Los nombres deben tener de 1 a 32 caracteres, ser únicos y usar solo letras, dígitos, `_` o `-`. La directiva se admite una vez y hasta tres nombres. Se registra una advertencia si no existe una location `cache_purge_queue_status`.

La zona de memoria compartida conserva tres slots de clase durante los reloads. Reordenar o quitar un nombre no reasigna sus contadores. Se rechaza un reload que necesite un cuarto nombre distinto; `nginx -t` no detecta este límite. Un reinicio completo de NGINX libera los slots.
<a id="cache_purge_legacy_status"></a>

## `cache_purge_legacy_status`

```
Syntax:  cache_purge_legacy_status on | off;
Default: — (obsolete; ignored)
Context: http
```

Directiva obsoleta, aceptada solo para migrar configuraciones. Ambos valores generan una advertencia y se ignoran; elimine la directiva. Los valores inválidos se rechazan. Sin coincidencias en una operación síncrona se devuelve `200 no_match`; limpieza física aceptada, `202 accepted`; invalidación de generación publicada, `200 invalidated`. Ya no se alterna entre `412` y `404`. Consulte el [contrato HTTP](../HTTP_RESPONSES.md).

<a id="cache_purge_vary_aware"></a>

## `cache_purge_vary_aware`

```
Syntax:  cache_purge_vary_aware on | off;
Default: off
Context: http
```

Con `on`, tras borrar el archivo principal en una purga exacta correcta, recorre el directorio y elimina los restantes con la misma cadena `KEY:`. Incluye variantes `Vary` y `gzip_vary` con una clave lógica común y rutas diferentes. Comprueba `\n` inmediatamente después de la clave para evitar falsas coincidencias de prefijo.

Desactivado por defecto porque cada purge exacto añade un recorrido completo. Actívelo para varias representaciones `Vary`/`gzip_vary`. El recorrido también se realiza si falta la entrada principal. Las máscaras y `purge_all` ya incluyen las variantes. Las claves Vary exactas distinguen mayúsculas y se limitan a 511 bytes; claves más largas devuelven `400 invalid_selector` antes de borrar nada.

La invalidación por generaciones cubre todas las representaciones de la clave lógica sin esta opción.

<a id="cache_purge_namespace"></a>

## `cache_purge_namespace`

```text
Syntax:  cache_purge_namespace <name> <size> <state-directory>;
Default: none
Context: http
```

Agrupa claves lógicas que comparten reglas de invalidación. Declare el espacio de nombres antes de usarlo en `cache_purge_key`. Su nombre debe contener 1–32 letras ASCII, dígitos, `_` o `-`. El tamaño de memoria compartida debe ser de al menos ocho páginas de memoria; esta asignación está separada de la cola de limpieza, y declarar un espacio de nombres también crea la cola de tareas. Cada espacio de nombres debe usar un directorio de estado distinto: una escritura duplicada se rechaza en tiempo de configuración, y dos espacios de nombres que resuelven al mismo directorio (por un enlace simbólico o un bind mount) abortan el arranque con retroceso. Cambiar el tamaño, la ruta o el nombre, o añadir o quitar un espacio de nombres, exige un reinicio completo; un reload que lo intenta se rechaza y la configuración antigua sigue sirviendo.

El directorio de estado conserva la época y las reglas del espacio de nombres entre reinicios. Solo se usa mientras el master puede confiar en él; véase [requisitos de confianza](#namespace-trust-requirements) y [modos degradado y desactivado](#namespace-degraded-and-disabled-modes). El contrato de reinicio en sí está descrito en [operaciones](OPERATIONS.es.md#the-clean-restart-contract).

<a id="namespace-state-directory-layout"></a>

### Disposición del directorio de estado

La ruta se normaliza en tiempo de configuración: los separadores repetidos se colapsan, se quita el separador final y se rechazan los componentes `.` o `..`, de modo que el registro de linaje es siempre un hermano verdadero del directorio. En POSIX el master crea el directorio con modo `0700` si falta y nunca lo registra en las rutas que NGINX entrega al usuario worker. En Windows se crea a través de las rutas de NGINX.

| Fichero | Propietario y modo | Propósito |
|---|---|---|
| `<state-directory>/` | master, `0700` | Directorio; cada fichero dentro se alcanza de forma relativa al descriptor que el master verificó al arrancar |
| `<state-directory>/<hex(name)>.state` | master, `0600` | Instantánea de la época, los contadores y las reglas; el nombre es el nombre del espacio de nombres codificado en hexadecimal |
| `<state-directory>/<hex(name)>.running` | master, `0600` | Marcador dirty: presente mientras una ejecución está activa o no terminó limpiamente |
| `<state-directory>/<10 dígitos decimales>` | master, `0600` | Marcador de época; se crea con `O_EXCL` y se sincroniza con fsync antes de usar una época nueva |
| `<state-directory>/.lock` | master, `0600` | Bloqueo de escritura Linux open-file-description retenido por el master vivo |
| `<state-directory>.p4-lineage` | master, `0600` | Registro de linaje del lado de confianza en el directorio padre |
| `/var/lib/ngx-cache-purge/<sha1-hex de la ruta de estado>.lease` | master, `0600` | Lease de restauración preconfirmado en el directorio de control del módulo |

Los dos ficheros externos al directorio de estado no se alcanzan a través de ese descriptor. El registro de linaje se abre por su ruta absoluta, pero solo después de que el directorio padre del directorio de estado haya pasado la comprobación de privacidad del master, con `O_NOFOLLOW`, y se verifica con `fstat` (un fichero normal propiedad del master, con un único enlace, sin permisos para grupo ni otros y con la longitud exacta del registro). El lease se protege de la misma manera una vez que el directorio de control ha pasado su comprobación de confianza.

El directorio de control `/var/lib/ngx-cache-purge` se crea con modo `0700` en el primer uso, es independiente del directorio de estado y debe vivir en el host local del master. Mantenga el directorio de estado fuera de los directorios de caché y temporales y consérvelo mientras la caché pueda existir. Conserve en particular los marcadores de época: son lo que impide que un arranque en frío posterior extraiga una época que aún llevan ficheros de caché antiguos.

<a id="namespace-trust-requirements"></a>

### Requisitos de confianza

La confianza se decide por los privilegios reales en el arranque, nunca por una etiqueta como «rootless»:

- **Usuarios distintos.** El master y sus workers deben ejecutarse como usuarios distintos. Un master que no es root no puede cambiar de usuario, así que sus workers comparten siempre su UID; un master root con `user root` también lo comparte. En un despliegue con el mismo UID un worker puede falsificar la instantánea, los marcadores de época y sus sumas de control, así que el espacio de nombres nunca restaura ni publica una instantánea. Se ejecuta sin persistencia (una época aleatoria nueva en memoria, la invalidación sigue en memoria, no se escribe ningún estado restaurable) solo mientras el registro de linaje de confianza pueda revocarse, es decir, mientras el directorio padre del directorio de estado sea privado del master; en caso contrario la caché se desactiva y las peticiones pasan al origen. La causa es `same-uid` en ambos casos, con `persistence: "degraded"` o `"disabled"`. No existe opt-in.
- **Directorio de estado.** Propiedad del usuario que ejecuta el master y no escribible por grupo ni por otros. El master lo abre sin seguir enlaces simbólicos, registra dispositivo e inodo y ancla a ese descriptor cada operación posterior sobre sus ficheros; los demás bits de permiso se ajustan a `0700`. Una violación degrada el espacio de nombres (`state-directory`); corrija propietario y modo y reinicie. Devuelva una sola vez al usuario del master cualquier directorio que una versión anterior dejara perteneciendo al usuario worker, por ejemplo `chown <master-user> <state-directory> && chmod 0700 <state-directory>`. Los volúmenes montados que remapean propietarios necesitan la misma propiedad tal como la ve el master.
- **Directorio padre.** El directorio padre del directorio de estado contiene el registro de linaje y debe pertenecer al master y no ser escribible por grupo ni por otros. De lo contrario la restauración automática nunca puede revocarse, y la caché del espacio de nombres se desactiva (`parent-directory`) en lugar de servir un estado en el que no se puede confiar.
- **Directorio de control.** `/var/lib/ngx-cache-purge` y su directorio padre deben pertenecer al master y no ser escribibles por grupo ni por otros. La ejecución debe publicar ahí un lease RUNNING antes de aceptar su primera mutación; si no puede, la caché se desactiva (`control-directory`).
- **Fichero de bloqueo.** `.lock` debe ser un fichero normal propiedad del master, sin enlaces duros y sin permisos para grupo ni otros; cualquier otra cosa degrada el espacio de nombres (`state-lock`).
- **Antepasados.** La ruta de control, la ruta de estado, sus padres y cada antecesor relevante deben seguir sin ser escribibles por un atacante durante toda la vida de la caché. Un worker ordinario totalmente comprometido no debe obtener ninguna ruta para escribir en ellos.
- **Reglas en memoria compartida.** La época, los contadores de generación y el trie de reglas viven en memoria compartida, en la que cualquier worker puede escribir. El master los escribe en la instantánea tal como están al apagar, y no puede distinguir un PURGE legítimo de un cambio hecho por un worker comprometido, así que los requisitos anteriores protegen los ficheros persistentes, no su contenido. Restablezca el estado tras el compromiso de cualquier worker (véase la [guía de migración](MIGRATION.es.md#resetting-and-recovering-namespace-state)); de lo contrario el próximo apagado limpio persiste lo que el worker cambió allí y el próximo arranque lo restaura como fiable.

El código rechaza las rutas que actualmente no son de confianza y sirve degradado o desactivado. No detecta una reversión histórica: una pareja de instantánea y registro reescrita por un atacante equivalente al master, o un estado completo revertido fuera del límite asumido, no se nota, y la restauración automática vuelve a confiar en una ruta en cuanto sus permisos parecen correctos. Reparar permisos no es, por tanto, un procedimiento de recuperación; tras cualquier violación de este tipo restablezca el estado o configure una ruta de estado realmente nueva (véase la [guía de migración](MIGRATION.es.md#resetting-and-recovering-namespace-state)). Un ancla de confianza no reversible queda fuera del alcance de este módulo.

<a id="namespace-degraded-and-disabled-modes"></a>

### Modos degradado y desactivado

Los problemas de persistencia nunca detienen NGINX, con una excepción estrecha que no es un problema de persistencia: si la máscara de señales del master no puede restaurarse después de bloquear las señales para el watchdog, el proceso registra `[emerg]` y termina con estado 2 (véase [operación](OPERATIONS.es.md#shutdown-early-and-final-snapshots)). Cada espacio de nombres informa de su modo en la [respuesta de estado](#cache_purge_queue_status): un espacio de nombres sano no muestra ninguno de los campos; en caso contrario `persistence` es `degraded` o `disabled` y `degraded_reason` nombra la causa.

| `degraded_reason` | Desencadenante | Efecto |
|---|---|---|
| `same-uid` | El master y los workers comparten un UID | Nunca restaura ni publica una instantánea; sin persistencia con una época nueva en memoria mientras el registro de linaje pueda revocarse, en caso contrario caché desactivada con la misma causa |
| `state-directory` | El directorio de estado no puede crearse o abrirse, no es un directorio, o su propietario o modo son incorrectos; o un marcador dirty o de época no pudo crearse o probarse duradero | Sin persistencia; caché desactivada cuando un marcador no pudo probarse duradero |
| `state-lock` | No hay backend de bloqueo OFD en esta plataforma, o el fichero de bloqueo no es un fichero normal de confianza, propiedad del master y con un único enlace | Sin persistencia. Un binario para Windows nunca informa de esta causa: su comprobación previa y su paso de bloqueo están compilados fuera y el espacio de nombres se informa como activo sin restaurar nunca (véase [ámbito de plataforma](OPERATIONS.es.md#trust-model)) |
| `lock-contention` | Otro master vivo retiene el bloqueo de estado (actualización binaria, segundo contenedor) | Caché desactivada durante el resto de la vida de ese master; las peticiones pasan al origen; solo un reinicio completo la reactiva (véase la [guía de migración](MIGRATION.es.md#binary-upgrade)) |
| `no-entropy` | El CSPRNG del sistema operativo no entregó aleatoriedad | Caché desactivada; las peticiones pasan al origen |
| `parent-directory` | El directorio padre del directorio de estado no es privado del master | Caché desactivada; las peticiones pasan al origen; se deja un marcador dirty para que una reparación posterior de permisos no restaure la instantánea antigua |
| `control-directory` | No se pudo publicar un lease RUNNING en el directorio de control | Caché desactivada; las peticiones pasan al origen |
| `snapshot-io` | Falló una asignación de memoria mientras se analizaba en memoria una instantánea que había pasado las comprobaciones de lease y linaje | Sin persistencia. Una instantánea que no pasa una comprobación de enlace, propietario, modo, longitud, formato o suma de control se rechaza en su lugar con un `[warn]` y un arranque en frío, y nunca produce esta causa; ninguna prueba la cubre |
| `watchdog` | No se pudo crear o reiniciar el watchdog de apagado | Sin persistencia: no se escribe ninguna instantánea temprana ni final y el siguiente arranque es en frío; en su lugar caché desactivada cuando el registro de linaje no puede revocarse |

Cada resultado `degraded`, en el arranque o por una degradación en tiempo de ejecución, pasa por el mismo paso de revocación antes de que el espacio de nombres sirva: la ejecución envenena el registro de linaje y, cuando no puede —el directorio padre del directorio de estado no es privado del master, o el registro no puede escribirse—, la caché se desactiva en su lugar y la causa se conserva. Por tanto `same-uid`, `watchdog` y cualquier otra causa degradada también pueden aparecer con `persistence: "disabled"`. En modo `degraded` el espacio de nombres sirve e invalida desde memoria: PURGE y REFRESH siguen funcionando, no se escribe ninguna instantánea y el siguiente arranque es en frío. En modo `disabled` la caché del espacio de nombres se apaga: el módulo añade `$cache_purge_namespace_bypass` a `proxy_cache_bypass` y `proxy_cache_no_cache` (y a sus equivalentes FastCGI, SCGI y uWSGI) de cada location que vincula un espacio de nombres con una caché; el valor es `1` solo mientras el espacio de nombres está desactivado, y cada petición pasa entonces al origen sin leer ni escribir entradas de caché. PURGE y REFRESH responden `500 cache_unavailable`. El origen ve cada petición hasta que nginx se reinicia. Un modo decidido en el arranque se mantiene durante toda la ejecución, incluso entre reloads: un reload nunca reevalúa el entorno, así que un espacio de nombres con el mismo UID, con directorio no fiable o sin entropía conserva su modo, su causa y su época en memoria y no reanuda las escrituras de instantáneas ni la caché hasta que un reinicio completo decide de nuevo.

<a id="namespace-restore-rotation-and-reset"></a>

### Restauración, rotación y restablecimiento

Al arrancar, el master restaura `<hex(name)>.state` solo si se cumplen todas estas condiciones: no existe marcador dirty; un lease CLEAN del directorio de control nombra exactamente esta ruta de estado, época, serial y baseline; el directorio padre es privado del master; la instantánea y el registro de linaje son ficheros normales propiedad del master, con un único enlace y sin permisos para grupo ni otros; el digest SHA-1 del registro sobre la instantánea completa y sus campos de cabecera coincide; y la instantánea pasa la validación completa de formato en un modelo temporal privado antes de tocar ningún estado compartido. Cualquier violación — incluso con la CRC32 recalculada — se rechaza en voz alta con el contrato nombrado, arranca en frío con una época nueva y nunca restaura parcialmente. En caso contrario el espacio de nombres arranca en frío, sigue sirviendo y registra un `[warn]` que nombra la recuperación del operador. Un marcador dirty significa que la ejecución anterior no confirmó: la época rota para que cada entrada de caché existente quede inalcanzable, y las entradas invalidadas siguen inalcanzables. Cuando ambos candidatos de época exclusivos chocan con marcadores preexistentes, la caché se desactiva en lugar de cachear bajo una época en conflicto.

La instantánea detecta corrupción con una CRC32 pero no detecta falsificación; el SHA-1 del registro de linaje vincula la instantánea completa, de modo que un cuerpo reemplazado no puede pasar mientras el registro siga siendo de confianza. Ninguno de los dos es autenticación frente a un escritor con el mismo UID: ese despliegue nunca persiste, y un atacante equivalente al master queda fuera del límite. Una ejecución degradada revoca la restauración automática antes de servir envenenando el registro de linaje (un registro que nunca autoriza la restauración); si no puede, la caché se desactiva. El módulo nunca borra la instantánea ni el registro de linaje.

El límite de restablecimiento es uniforme: borrar solo los ficheros de estado o solo el lease nunca restaura la instantánea antigua (la ejecución rechazada arranca en frío y los reinicios en caliente se reanudan tras su propia confirmación limpia); borrar los ficheros de estado y el registro de lease, o configurar una ruta de estado realmente nueva, lo restablece todo de inmediato. El procedimiento está en la [guía de migración](MIGRATION.es.md#resetting-and-recovering-namespace-state).

### Apagado

El contrato de reinicio está documentado en [operaciones](OPERATIONS.es.md#the-clean-restart-contract): una instantánea temprana acotada y de mejor esfuerzo en un master en primer plano o en modo de proceso único, una instantánea final a la salida del master y ninguna promesa para un SIGKILL arbitrario. `nginx -t` y `nginx -T` solo validan la configuración: no bloquean, restauran, rotan, crean ni eliminan ningún estado y no arrancan el watchdog.

Una instantánea cuyas reglas no caben en la zona compartida configurada mantiene el espacio de nombres persistente, rota la época para invalidar cada entrada de caché existente y registra un `[alert]`; aumente `cache_purge_namespace` y reinicie nginx. Un fallo de asignación de reglas en tiempo de ejecución reinicia el espacio de nombres y devuelve `507 namespace_full` (`refresh_namespace_full` para REFRESH).

<a id="cache_purge_key"></a>

## `cache_purge_key`

```text
Syntax:  cache_purge_key <namespace> "<logical-key-expression>";
Default: none; inherited when configured
Context: http, server, location
```

Vincula el location a un espacio existente y expone `$cache_purge_key`. Use esa variable como valor completo de `proxy_cache_key`, `fastcgi_cache_key`, `scgi_cache_key` o `uwsgi_cache_key`, también en el location PURGE separado. Si la clave nativa expandida difiere de la generada, PURGE falla con `500` sin afirmar invalidación estricta. No use `$cache_purge_key` dentro de su propia expresión lógica. Las claves lógicas admiten 8096 bytes. Un PURGE cuya expresión se expande a una cadena vacía (por ejemplo, `"$arg_v"` sin el argumento) se rechaza con `400 empty_selector`; solo `*` y `purge_all` seleccionan todo el espacio. Además, todas las solicitudes con expresión vacía comparten una misma entrada de caché; incluya en la expresión una parte no vacía, como el URI. Vincule solo locations participantes si otros necesitan semántica anterior; no hay forma `off` para anular una vinculación heredada.

<a id="proxy_cache_refresh"></a>

## `proxy_cache_refresh`

```text
Syntax:  proxy_cache_refresh <zone> "<native-key-expression>";
Default: off
Context: location
```

Crea un endpoint REFRESH explícito solo para peticiones principales; otros métodos devuelven `405`. Exige vinculación `cache_purge_key`, `$cache_purge_key` como expresión nativa y perfil refresh. La clave lógica expandida selecciona clave exacta, prefijo con `*` final o `*` para el espacio en esa ruta. Proteja el location con acceso/autenticación nativos. REFRESH solo admite caché proxy; PURGE sigue disponible para los cuatro protocolos.

<a id="cache_purge_refresh_profile"></a>

## `cache_purge_refresh_profile`

```text
Syntax:  cache_purge_refresh_profile <internal-uri> <logical-key-prefix>;
Default: none
Context: location
```

Asocia una representación conocida a un location proxy interno literal. Al quitar el prefijo exacto, sensible a mayúsculas/minúsculas, debe quedar una URI de origen iniciada por `/`; se conservan query string y escapes. El módulo no deduce hosts ni busca `://` en claves. El destino exige `internal`, caché desactivada, reenvío de cabeceras/cuerpo desactivado, método HEAD, Host literal no vacío y cabeceras de representación literales. Las cabeceras condicionales deben usar exactamente `$cache_purge_refresh_etag` y `$cache_purge_refresh_last_modified`; `$cache_purge_refresh_uri` suministra la URI a `proxy_pass`. Estas variables puras solo tienen sentido en probes. La validación ocurre en preaccess, incluidos redireccionamientos internos. El administrador debe garantizar la misma representación de origen que identifica la clave; Vary se omite porque los metadatos nativos no conservan las cabeceras originales.

Configure `proxy_intercept_errors off` en el location de probe. Se rechaza la interceptación heredada para que un error de origen no se transforme en éxito invalidante.

<a id="cache_purge_refresh_timeout"></a>

## `cache_purge_refresh_timeout`

```text
Syntax:  cache_purge_refresh_timeout <time>;
Default: 10s
Context: http, server, location
Range:   1ms .. 1h
```

Limita el envío de nuevos recorridos/probes por página, incluida la espera del explorador del worker. Al expirar, detiene trabajo nuevo y marca respuesta incompleta. HEAD ya activo termina según `proxy_connect_timeout`, `proxy_send_timeout` y `proxy_read_timeout`: configúrelos explícitamente. No es un plazo absoluto de respuesta ni interrumpe una llamada al sistema. Desconexión y cierre ordenado detienen nuevos envíos, conservando memoria del hilo activo hasta la finalización nativa.

<a id="cache_purge_refresh_batch"></a>

## `cache_purge_refresh_batch`

```text
Syntax:  cache_purge_refresh_batch <number>;
Default: 32
Context: http, server, location
Range:   1 .. 256
```

Define cuántas entradas coincidentes recoge una página REFRESH antes de responder. La página siempre inicia el recorrido en la raíz de la caché, así que un selector con muchas entradas se reparte en varias páginas y los directorios pendientes se recorren de nuevo en cada una. Un lote mayor reduce el número de páginas y el recorrido repetido, a costa de más memoria por petición.
