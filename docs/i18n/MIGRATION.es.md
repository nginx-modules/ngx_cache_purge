# ngx_cache_purge

[README](README.es.md) · [Directivas](DIRECTIVES.es.md)

<a id="migration"></a>

## Migración

<a id="queue-and-status-changes"></a>

### Cambios de cola y estado

Los cambios de estructura SHM requieren un reinicio completo. Se conservan la sintaxis método/ACL y los manejadores de protocolo. v4 usa JSON por defecto, códigos coincidentes en cabecera y cuerpo y `200 no_match` cuando falta la entrada. `cache_purge_legacy_status` solo genera una advertencia. Actualice los clientes según el [contrato HTTP](../HTTP_RESPONSES.md). La capacidad incluye tareas asignadas; la sobrecarga espera admisión. Los duplicados activos pueden programar otra pasada.

Estado añade campos sin retirar nombres existentes. `requests.overflow` cuenta ahora esperas de admisión. Métricas aproximadas usan acumuladores de 64 bits. Con hilos, referenciar `default` lo registra automáticamente; use un pool con nombre para aislar E/S. Solo configurar estado ya asigna SHM.

Generaciones y REFRESH requieren activación explícita en v4.0. Vincule `cache_purge_key` y use `$cache_purge_key` como clave nativa completa en todos los locations participantes. Cambian los nombres físicos: archivos anteriores quedan fríos hasta expiración nativa o limpieza heredada explícita. Conserve marcadores con la caché. Locations PURGE existentes no obtienen REFRESH. Usuarios de PR60 experimental deben configurar endpoint/perfil y paginar; respuesta ilimitada, deducción URI/Host y ampliación implícita de métodos de PR60 no son garantías de compatibilidad.

<a id="enabling-namespace-persistence"></a>

### Habilitar la persistencia del espacio de nombres

Las claves de generación son opt-in (véase arriba). Conservar la época y las reglas de un espacio de nombres entre reinicios ordenados es otro opt-in con requisitos previos. El contrato está en [operación con claves de generación](OPERATIONS.es.md#the-clean-restart-contract); la referencia, en [directivas](DIRECTIVES.es.md#cache_purge_namespace).

1. Ejecute el master y sus workers como usuarios distintos. Un master root con `user nobody;` (o cualquier otro usuario worker) cumple. Un master que no es root, `user root` y nginx rootless no cumplen: una ejecución así nunca restaura ni publica una instantánea, y no existe opt-in. Se ejecuta sin persistencia (`degraded_reason: same-uid`) solo mientras el registro de linaje pueda revocarse, es decir, mientras el directorio padre del directorio de estado pertenezca al master y no sea escribible por grupo ni por otros; en caso contrario su caché está desactivada y las peticiones pasan al origen con la misma causa. Solo Linux proporciona los backends de bloqueo y de descriptor necesarios.
2. Prepare el directorio padre del directorio de estado. Debe pertenecer al usuario del master y no ser escribible por grupo ni por otros, porque el registro de linaje se escribe junto al directorio. Para un master root y el directorio de estado `/var/lib/nginx/cache-purge`:
   ```sh
   install -d -o root -g root -m 0755 /var/lib/nginx
   ```
   El master crea el directorio de estado con modo `0700` cuando falta. Si una versión anterior lo dejó perteneciendo al usuario worker, devuélvalo una vez: `chown root /var/lib/nginx/cache-purge && chmod 0700 /var/lib/nginx/cache-purge`. Un volumen montado debe presentar al master la misma propiedad.
3. Prepare la ubicación del directorio de control. El módulo crea `/var/lib/ngx-cache-purge` con modo `0700` en el primer uso; su padre (`/var/lib`) debe pertenecer al usuario del master y no ser escribible por grupo ni por otros, y la ubicación debe ser escribible por el master. En un contenedor, asegúrese de que no sea un montaje de solo lectura o propiedad del worker. Si no se puede publicar un lease ahí, la caché del espacio de nombres queda desactivada (`control-directory`).
4. Mantenga el directorio local. Los sistemas de ficheros de red, y un directorio de estado compartido entre hosts o entre versiones distintas del módulo, quedan fuera de la garantía de confianza.
5. Declare el espacio de nombres, vincúlelo con `cache_purge_key`, use `$cache_purge_key` como clave de caché nativa e inicie nginx. Compruebe el registro y la respuesta de estado: un espacio de nombres sano no muestra ningún campo `persistence`. El primer arranque es en frío por definición, porque aún no existe ninguna instantánea.
6. Detenga nginx de forma ordenada para que se confirme la primera instantánea y vuelva a iniciarlo: la respuesta de estado conserva la misma `epoch` y las entradas no tocadas vuelven a ser HIT. Un apagado sucio, una terminación antes de completarse la instantánea o una ejecución degradada hace rotar la época en el siguiente arranque, y todas las entradas vuelven a ser MISS.

Un reload nunca reevalúa el entorno: cambiar el usuario worker o corregir un directorio solo surte efecto tras un reinicio completo. Cambiar el tamaño, la ruta o el nombre del espacio de nombres requiere de todos modos un reinicio completo.

Comportamiento que acompaña al binario con persistencia: PURGE y REFRESH responden `500 cache_unavailable` mientras la caché de un espacio de nombres está desactivada; las invalidaciones que llegan después de que haya comenzado una instantánea de apagado se rechazan, el cliente no recibe una respuesta de éxito y el registro nombra el rechazo; y `namespaces[].epoch` en la respuesta de estado se conserva entre reinicios limpios y fiables en lugar de cambiar en cada reinicio completo. Véase [respuestas HTTP](../HTTP_RESPONSES.md).

<a id="resetting-and-recovering-namespace-state"></a>

### Restablecer y recuperar el estado del espacio de nombres

El módulo nunca elimina una instantánea ni un registro de linaje, y no puede detectar una reversión completa realizada fuera del límite asumido. Un restablecimiento es por tanto una acción del operador con un límite definido:

| Acción | Efecto |
|---|---|
| Eliminar solo los ficheros de estado (`<hex(name)>.state`, marcadores, ficheros de época) o solo el registro de lease | La instantánea antigua nunca se restaura: el siguiente arranque es en frío, escribe una instantánea y un lease nuevos, y los reinicios en caliente se reanudan tras su propia confirmación limpia |
| Eliminar los ficheros de estado y el registro de lease, o configurar una ruta de estado realmente nueva | Todo se restablece de inmediato: el siguiente arranque es un arranque en frío silencioso |
| Reparar solo permisos | No es una recuperación. La restauración automática vuelve a fiarse de una ruta reparada; tras cualquier infracción use una de las filas anteriores |

Use el restablecimiento cuando el directorio de estado, su padre, el directorio de control o un antecesor haya sido escribible por un atacante o por el usuario worker en algún momento; cuando se haya comprometido un worker, aunque ningún atacante haya escrito nunca el directorio de estado, porque las reglas viven en memoria compartida y el próximo apagado limpio persiste lo que un worker hostil haya cambiado allí; cuando una instantánea o un registro de linaje se haya sustituido fuera del módulo; después de una ejecución degradada cuando no deba quedar estado antiguo; antes de volver a actualizar a una versión con persistencia después de que se haya ejecutado una versión sin ella (véase [Revertir](#rolling-back)); o cuando el registro nombre una restauración rechazada y se prefiera un estado limpio a esperar la siguiente confirmación limpia.

Un arranque rechazado o degradado nunca es motivo para vaciar el directorio de caché de NGINX: los ficheros de caché llevan la época en la clave, de modo que una época rotada los vuelve inalcanzables por sí sola, y expiran a través del gestor de caché normal.

<a id="binary-upgrade"></a>

### Actualización binaria

Un master que arranca mientras el anterior sigue vivo encuentra retenido el bloqueo de estado y desactiva la caché de cada espacio de nombres persistente durante toda su vida, con la causa `lock-contention`: las peticiones pasan al origen y PURGE y REFRESH responden `500 cache_unavailable`. Nada reactiva la caché en tiempo de ejecución; ni una recarga ni la salida del master antiguo cambian eso. Tras una actualización binaria (`USR2`) reinicie nginx por completo para recuperar la caché. Un master que solo arranca después de que el anterior haya terminado restaura con normalidad, que es lo que hace un detener y arrancar ordenados.

<a id="rolling-back"></a>

### Revertir

Una versión sin persistencia de espacios de nombres deja intacto el directorio de estado. Si una versión así se ejecuta sobre una caché que la versión con persistencia persistió y más tarde vuelve a actualizar, la última instantánea limpia se restaura tal como era. Su época vuelve a hacer accesibles todos los ficheros de caché anteriores a la reversión, incluidos los objetos sobre los que se ejecutó un PURGE mientras la otra versión se ejecutaba, porque esa versión no pudo registrar esos PURGE. Restablezca el estado antes de volver a actualizar: elimine los ficheros de estado y el registro de lease, o configure una ruta de estado realmente nueva. El siguiente arranque será entonces un arranque en frío con una época nueva.

<a id="from-the-original-frickle-module"></a>

### Desde el módulo FRiCKLE original

Se conservan las formas método/lista de acceso y zona/clave. Las entradas ausentes devuelven `200 no_match`; elimine `cache_purge_legacy_status` y actualice los clientes. Para activar el procesamiento en segundo plano, añada:

```nginx
http {
    cache_purge_background_queue on;
}
```

<a id="from-nginx-selective-cache-purge-module"></a>

### Desde nginx-selective-cache-purge-module

Sustituya el módulo: la cola está integrada. Traslade los parámetros anteriores a `cache_purge_queue_size`, `cache_purge_batch_size` y `cache_purge_throttle_ms`.
