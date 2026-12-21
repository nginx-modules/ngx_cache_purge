[ngx_cache_purge](README.de.md)

<a id="directives"></a>

# Direktiven

<a id="proxy_cache_purge"></a>

## `proxy_cache_purge`

```
Syntax:  proxy_cache_purge on | off;
         proxy_cache_purge <method> [purge_all] from all | <cidr> ...;
         proxy_cache_purge <zone> "<key_expression>";
Default: off
Context: http, server, location
```

**Inline-Form** (`from …`) — fängt die genannte HTTP-Methode in einer Proxy-Location ab und löscht den passenden Eintrag. `on` steht für `PURGE`, `off` deaktiviert Purge. Eine CIDR-Liste begrenzt optional die erlaubten Adressen; `from all` erlaubt jede Adresse. `purge_all` vor `from` leert die gesamte Cache-Zone unabhängig vom Anfrage-URI.

**Separate Location** (Zone und Schlüssel als Argumente) — nur innerhalb einer Purge-Location erlaubt, typischerweise einer Regex-Location zur Schlüsselerfassung. Sucht die Zone nach Namen und löscht anhand des kompilierten Schlüsselausdrucks. Diese Form darf nicht zusammen mit `proxy_cache` oder `proxy_pass` in derselben Location verwendet werden.

<a id="fastcgi_cache_purge"></a>

## `fastcgi_cache_purge`

```
Syntax:  fastcgi_cache_purge on | off;
         fastcgi_cache_purge <method> [purge_all] from all | <cidr> ...;
         fastcgi_cache_purge <zone> "<key_expression>";
Default: off
Context: http, server, location
```

Entspricht `proxy_cache_purge` für FastCGI-Zonen, die mit `fastcgi_cache` / `fastcgi_cache_path` konfiguriert sind.

<a id="scgi_cache_purge"></a>

## `scgi_cache_purge`

```
Syntax:  scgi_cache_purge on | off;
         scgi_cache_purge <method> [purge_all] from all | <cidr> ...;
         scgi_cache_purge <zone> "<key_expression>";
Default: off
Context: http, server, location
```

Entspricht `proxy_cache_purge` für SCGI-Zonen, die mit `scgi_cache` / `scgi_cache_path` konfiguriert sind.

<a id="uwsgi_cache_purge"></a>

## `uwsgi_cache_purge`

```
Syntax:  uwsgi_cache_purge on | off;
         uwsgi_cache_purge <method> [purge_all] from all | <cidr> ...;
         uwsgi_cache_purge <zone> "<key_expression>";
Default: off
Context: http, server, location
```

Entspricht `proxy_cache_purge` für uWSGI-Zonen, die mit `uwsgi_cache` / `uwsgi_cache_path` konfiguriert sind.

<a id="cache_purge_response_type"></a>

## `cache_purge_response_type`

```
Syntax:  cache_purge_response_type json | html | xml | text | none;
Default: json
Context: http, server, location
```

Wählt das Format erfolgreicher PURGE-Antworten; Standard ist JSON. `Cache-Purge-Code` und der Ergebniscode im Antwortkörper stimmen überein. Modulantworten enthalten `Cache-Control: no-store`; Fehler verwenden `application/problem+json` nach RFC 9457. Textschlüssel werden maskiert, binäre Schlüssel verlustfrei als Base64 mit Kodierungsangabe ausgegeben.

`none` unterdrückt den PURGE-Antwortkörper: abgeschlossene Erfolge liefern `204`, angenommene Hintergrundarbeit weiterhin `202`, Fehler weiterhin 4xx/5xx. Status und REFRESH behalten strukturiertes JSON. Siehe [HTTP-Vertrag](../HTTP_RESPONSES.md) für Codes, Felder und Grenzen.

<a id="cache_purge_background_queue"></a>

## `cache_purge_background_queue`

```
Syntax:  cache_purge_background_queue on | off;
Default: off
Context: http
```

Aktiviert verzögerte Platzhalter- und `purge_all`-Operationen. Nach Aufnahme oder Zusammenfassung mit einem identischen wartenden oder laufenden Auftrag wird `202 Accepted` zurückgegeben. Exakte Purges bleiben unverändert.

Dieser Schalter steuert Legacy-Wildcard-/All-Verhalten. Eine `cache_purge_key`-Bindung nutzt immer verzögerte physische Bereinigung und logische `200`-Antworten, auch bei ausgeschaltetem Schalter.

Bei voller Warteschlange oder fehlgeschlagener Auftragsallokation bleibt die Anfrage bis zur Aufnahme offen. Während des Wartens findet kein eigener Verzeichnisdurchlauf statt. Duplikate wartender oder laufender Aufträge können auch bei voller Kapazität angenommen werden. Kann der kleine Wartezustand der Anfrage nicht allokiert werden, folgt `500`. Beim Verbindungsabbruch entfernt Cleanup den Timer und verringert die Warteanzeige.

Für diesen Schalter und `cache_purge_vary_aware` gilt der zuletzt deklarierte Wert. Ungültige Werte werden abgelehnt. `cache_purge_legacy_status` ist veraltet und wird ignoriert. Threads und Lebenszyklus: [Ausführungsmodell](../ARCHITECTURE.md#execution-model).

<a id="cache_purge_queue_size"></a>

## `cache_purge_queue_size`

```
Syntax:  cache_purge_queue_size <number>;
Default: 1024
Minimum: 1
Context: http
```

Maximale Zahl ausstehender Aufträge über alle Cache-Pfade. Wartende und zugewiesene Aufträge belegen Kapazität. Duplikate verwenden eine Allokation gemeinsam; eine Wiederholung behält Allokation und Kapazitätsplatz. Unterschiedliche Aufträge warten auf einen freien Platz.

Die gemeinsame Zone entsteht, sobald Hintergrundverarbeitung oder ein Status-Endpunkt konfiguriert ist. Kapazitätsänderungen erfordern einen Neustart, auch wenn sie auf dieselbe Zonengröße gerundet werden. Reload lehnt Größenänderungen ab, um angenommene Arbeit zu erhalten. Zusätzliche Cache-Wurzeln können ebenfalls mehr Zonenspeicher und einen Neustart erfordern. Wichtige wartende und aktive Arbeit vorher abarbeiten lassen.

Auch die Deklaration eines Namespace erzeugt die Aufgabenwarteschlange.

Die Zonengröße umfasst Auftragsspeicher, Pfadmetadaten und ausgerichtete Worker-Metriken. Sie hängt vom Build und der Anzahl der Cache-Pfade ab; siehe [Speicherbemessung](../OPERATIONS.md#memory-sizing).

<a id="cache_purge_thread_pool"></a>

## `cache_purge_thread_pool`

```
Syntax:  cache_purge_thread_pool <name>;
Default: default
Context: http, server, location
```

Wählt mit normaler Vererbung den Executor angenommener Hintergrundaufträge. Beispiel:

```nginx
thread_pool purge_io threads=2 max_queue=128;
http {
    cache_purge_background_queue on;
    cache_purge_thread_pool purge_io;
}
```

NGINX validiert benannte Pools und meldet Abschlüsse über das native Task-Event. Private Pool-Strukturen oder eigene Abschlusswarteschlangen werden nicht kopiert. Bei Thread-Unterstützung müssen benannte Pools existieren. Ohne Threads und unter Windows wird die Direktive akzeptiert und in begrenzten Event-Loop-Schritten gearbeitet. Ein voller ausgewählter Pool verzögert den Auftrag; er verlagert I/O nicht in die Event-Loop. Eigene Pools benötigen zusätzliche Thread-Stacks und Kontextwechsel.

<a id="cache_purge_batch_size"></a>

## `cache_purge_batch_size`

```
Syntax:  cache_purge_batch_size <number>;
Default: 10
Minimum: 1
Maximum: 64
Context: http
```

Maximale Zahl bearbeiteter Aufträge je Worker zwischen Drosselungspausen. Fortschritt bleibt über Cursor-Schritte und Thread-Abschlüsse erhalten. Eine leere Warteschlange beendet die aktuelle Gruppe. Werte über 64 werden mit einer Konfigurationswarnung auf 64 begrenzt; null ist ungültig.

Gesteuert werden Aufträge, nicht Dateien oder Callback-Dauer. Kleinere Werte erzeugen mehr Pausen zwischen Aufträgen, unterbrechen aber keinen aktiven Thread-Durchlauf. Zur Abstimmung der Plattenlast zusammen mit `cache_purge_throttle_ms` verwenden.

<a id="cache_purge_throttle_ms"></a>

## `cache_purge_throttle_ms`

```
Syntax:  cache_purge_throttle_ms <time>;
Default: 10ms
Minimum: 1ms
Context: http
```

Pause zwischen Hintergrund-Auftragsgruppen. Akzeptiert `10ms`, `500ms`, `1s` und zusammengesetzte Werte in Anführungszeichen wie `"2s 500ms"`. Eine bloße Ganzzahl bedeutet Millisekunden: `10` entspricht `10ms`. Ohne Einheit erscheint eine Konfigurationswarnung; eine ausdrückliche Einheit vermeidet sie.

Ein untätiger Worker prüft nach dem Zehnfachen dieses Intervalls erneut. Unvollständige Schritte und erneute Mutex-Versuche verwenden 1-ms-Timer. Timerwerte sind minimale Planungsintervalle, keine Fristen. Null und Werte oberhalb des sicheren plattformspezifischen Bereichs werden abgelehnt.

Aufnahme-, Pool- und verzögerte Löschwiederholungen werden im Abstand von 10 ms geprüft.

<a id="cache_purge_queue_status"></a>

## `cache_purge_queue_status`

```
Syntax:  cache_purge_queue_status <cache_path>;
Default: not configured
Context: location
```

Liefert für GET/HEAD einen JSON-Snapshot mit `Cache-Control: no-store`. Der Pfad muss eine konfigurierte Cache-Wurzel bezeichnen. Unbekannte Pfade verhindern das Laden der Konfiguration, auch bei deaktivierter Hintergrundverarbeitung. Den Zugriff begrenzen:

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

`queue` beschreibt die gemeinsame Warteschlange aller Cache-Pfade:

| Feld | Typ / Einheit | Bedeutung |
|---|---|---|
| `size` | Ganzzahl / Aufträge | Auf einen Worker wartende Aufträge |
| `running` | Ganzzahl / Aufträge | Zugewiesene Aufträge einschließlich Pool-Wartezeit |
| `max_size` | Ganzzahl / Aufträge | Kapazität für wartende und zugewiesene Aufträge |
| `wait_time` | Ganzzahl / Millisekunden | Alter des ältesten wartenden Auftrags; bei leerer Queue null |
| `full` | Boolean | Die abgelesene Summe wartender und zugewiesener Aufträge erreicht die Kapazität |

`cache` beschreibt die in dieser Location gewählte Cache-Wurzel:

| Feld | Typ / Einheit | Bedeutung |
|---|---|---|
| `pending.total` | Ganzzahl / Aufträge | Wartende Aufträge dieses Caches |
| `pending.full` | Ganzzahl / Aufträge | Wartende `purge_all`-Aufträge als Teil von `pending.total` |
| `active` | Ganzzahl / Aufträge | Zugewiesene Aufträge bis zum Abschluss der Abrechnung |
| `requests.overflow` | Ganzzahl / Anfragen | Anfragen mit Aufnahme-Wartezeit, einschließlich Mutex- und Allokationsdruck |
| `requests.deduplicated` | Ganzzahl / Anfragen | Mit wartender oder laufender Arbeit zusammengefasste Anfragen |
| `requests.waiting` | Ganzzahl / Anfragen | Aktuell auf Aufnahme wartende Anfragen dieses Caches |
| `files.deleted` | Ganzzahl / Dateien | Erfolgreiche Hintergrund-Unlinks, bei Durchlaufabschluss gemeldet |
| `files.errors` | Ganzzahl / Fehler | Hintergrund-Unlink-Fehler außer bereits fehlenden Dateien |
| `files.bytes` | Ganzzahl / Bytes | Geschätzte logische Größen erfolgreich entfernter Dateien |
| `responses.hit`, `responses.miss` | Ganzzahl / Hauptanfragen | In der Log-Phase beobachtete Core-HIT- und MISS-Entscheidungen |
| `responses.hit_ratio` | Zahl / 0..1 | HIT / (HIT + MISS), ohne Beobachtungen null |
| `responses.by_class.<name>.hit`, `.miss` | Ganzzahl / Hauptanfragen | HIT- und MISS-Entscheidungen für Anfragen der Klasse `<name>`; Teilmenge der Gesamtzähler |
| `responses.by_class.<name>.hit_ratio` | Zahl / 0..1 | HIT / (HIT + MISS) dieser Klasse oder null ohne Beobachtungen |
| `logical.invalidations` | Ganzzahl / Entscheidungen | Veröffentlichte Generationsinvalidierungen einschließlich Duplikaten und REFRESH |
| `cleanup.scan_errors` | Ganzzahl / Fehler | Hintergrundfehler bei Metadaten, Open, Read, Close oder Speicherzuteilung |
| `cleanup.retries` | Ganzzahl / Durchläufe | Wegen Fehlern zusätzlich geplante Bereinigungsdurchläufe |
| `cleanup.exhausted` | Ganzzahl / Aufgaben | Nach drei erfolglosen Wiederholungen beendete Aufgaben |

`namespaces` enthält die konfigurierten `cache_purge_namespace`-Einträge unabhängig vom Cache dieser Location: Alle Cache-Pfade eines Namensraums teilen dessen Generationszustand. Jeder Eintrag wird unter der Sperre seines Namensraums kopiert. Die Einträge werden einzeln erfasst; die Liste ist kein globaler Snapshot.

| Feld | Typ / Einheit | Bedeutung |
|---|---|---|
| `name` | Zeichenkette | Name des Namensraums im Cache-Schlüsselpräfix `p4:<name>:` |
| `epoch` | Zeichenkette / 10 Ziffern | Epoche des laufenden Namensraumzustands; bleibt über einen sauberen, vertrauenswürdigen Neustart erhalten und rotiert sonst |
| `baseline` | Zeichenkette / 16 Hexadezimalziffern in Kleinschreibung | Generation der Schlüssel, die keine Regel erhöht hat; eine Invalidierung des gesamten Namensraums setzt sie auf `serial` |
| `serial` | Zeichenkette / 16 Hexadezimalziffern in Kleinschreibung | Bei 1 beginnende Sequenznummer, die mit jeder veröffentlichten Invalidierung dieser Epoche steigt |
| `committed_serial` | Zeichenkette / 16 Hexadezimalziffern in Kleinschreibung | In einem aktiven Namensraum nur sichtbar, solange die Evidenz „laut“ ist, in einem degradierten oder abgeschalteten Eintrag immer (siehe unten): Sequenznummer der zuletzt vollständig committeten Invalidierung; ein Snapshot veröffentlicht keinen sauberen Zustand, solange dieser Wert hinter `serial` zurückliegt oder eine Mutation läuft, sodass eine unterbrochene Mutation nie hinter einem sauberen Lease stehen kann |
| `mutation_in_progress` | Boolesch | In einem aktiven Namensraum nur sichtbar, solange die Evidenz „laut“ ist, in einem degradierten oder abgeschalteten Eintrag immer (siehe unten): `true`, während eine Invalidierung zwischen ihren dauerhaften Mutationsschritten steht; der Namensraum bedient weiter, aber kein Snapshot darf sauber veröffentlichen, bevor die Mutation committet ist |
| `poisoned` | Boolesch | In einem aktiven Namensraum nur sichtbar, solange die Evidenz „laut“ ist, in einem degradierten oder abgeschalteten Eintrag immer (siehe unten): `true`, sobald der endgültige Shutdown-Snapshot eine unvollendete Mutation beobachtet hat (ein toter Mutator): jeder weitere Snapshot dieses Laufs verweigert die saubere Veröffentlichung und der nächste Start rotiert |
| `full` | Ganzzahl / Ereignisse | Regel-Allokationsfehler, die diesen Namensraum zurückgesetzt haben; nicht null bedeutet, dass `cache_purge_namespace` erschöpft war |
| `rules` | Boolesch | `true`, solange eine exakte oder Präfix-Invalidierung aktiv ist, bis zur nächsten Invalidierung des gesamten Namensraums (Speichermangel im gemeinsamen Speicher kann eine Invalidierung ebenfalls auf den ganzen Namensraum ausweiten) |
| `persistence` | Zeichenkette | Nur sichtbar, wenn der Lauf nicht vollständig persistent ist: `degraded` läuft nicht persistent (Epoche im Arbeitsspeicher), `disabled` läuft mit abgeschaltetem Cache und leitet jede Anfrage an den Origin durch |
| `degraded_reason` | Zeichenkette | Zusammen mit `persistence`: `same-uid` (Master und Worker teilen eine UID; nur dann nicht persistent, wenn der Lineage-Datensatz widerrufen werden kann, sonst ist der Cache abgeschaltet), `state-directory` (das Zustandsverzeichnis, ein Dirty-Marker oder ein Epochen-Marker konnte nicht angelegt, verifiziert oder als dauerhaft erwiesen werden), `state-lock` (kein OFD-Lock-Backend, oder die Sperrdatei ist keine vertrauenswürdige reguläre Datei), `lock-contention` (ein anderer lebender Master hält das Lock; der Cache ist abgeschaltet), `snapshot-io` (eine Speicher-Allokation schlug fehl, während ein Snapshot, der die Lease- und Lineage-Prüfungen bestanden hatte, in den Arbeitsspeicher geparst wurde), `no-entropy` (der CSPRNG des Betriebssystems war nicht verfügbar; der Cache ist abgeschaltet), `watchdog` (der Shutdown-Watchdog konnte nicht angelegt oder neu gestartet werden; in diesem Lauf wird kein Snapshot geschrieben), `parent-directory` (das übergeordnete Verzeichnis des Zustandsverzeichnisses ist nicht master-privat; der Cache ist abgeschaltet), `control-directory` (ein laufendes Restore-Lease konnte nicht im Kontrollverzeichnis veröffentlicht werden; der Cache ist abgeschaltet). Siehe [degradierte und abgeschaltete Modi](#namespace-degraded-and-disabled-modes) |

Die drei Mutations-Evidenzfelder werden nur von einem aktiven Namensraum weggelassen, solange sie nur den gesunden Standardwert wiederholen würden (ein vollständig committeter Namensraum); sie erscheinen, sobald eines `true` ist, eine Mutation läuft oder `committed_serial` hinter `serial` zurückliegt. Jeder `degraded`- oder `disabled`-Eintrag führt alle drei mit, zusammen mit `persistence` und `degraded_reason`, selbst an ihren gesunden Werten; ihr bloßes Vorhandensein bedeutet in einem solchen Eintrag nichts. `baseline` und `serial` haben dieselbe feste Breite wie die Generation im Cache-Schlüssel und lassen sich als Zeichenketten vergleichen. `namespaces_complete` ist `false`, wenn die Liste für die Antwort gekürzt wurde. Zurückgegebene Einträge bleiben verwendbar; ein fehlender Namensraum gilt als unbekannt. Siehe [Cache-Dateien im Generationsmodus lesen](OPERATIONS.de.md#reading-cache-files).

`pending.full` zählt Gesamtcache-Operationen. Ein Platzhalterschlüssel `*` bleibt ein eigener Operationstyp. `active` enthält Pool-Wartezeit. Aktive Aufträge sind nicht in `queue.size` oder `pending.total` enthalten, belegen aber Aufnahmekapazität.

Bei zusammengefassten Namespace-Durchläufen folgt `pending.full` der Klassifikation der zuerst angenommenen Aufgabe. REFRESH-Scans/-Probes gehören weder zur PURGE-Queue-Tiefe noch zu deren Löschfehlerzählern. Rotierte Wiederholungen können bewirken, dass `wait_time` das abgetastete Alter des Kopfes statt des ältesten Eintrags angibt.

Jeder Prozess-Slot hat genau einen schreibenden Event-Loop-Thread; Anfang und Schrittweite sind an Cache-Lines ausgerichtet. Threads liefern Ergebnisse über Abschlussereignisse zurück. Statusleser verwenden weder Warteschlangen-Mutex noch atomisches Fetch-Add, auch nicht mit Inkrement null. Auf 64-Bit-Builds werden Zähler mit einfachen ausgerichteten volatile Loads und Stores gelesen und geschrieben. Auf 32-Bit-Builds schützen begrenzte Sequenzprüfungen die 64-Bit-Lesezugriffe; dort kann ein gerade beschriebener Shard in einem Sample fehlen. Felder sind Näherungswerte und keine gemeinsame Worker-Transaktion. Die Aufnahme verwendet ausschließlich gesperrten Kontrollzustand, niemals Monitoring-Werte.

Kumulative Zähler sättigen beim Maximum einer vorzeichenlosen 64-Bit-Zahl, überstehen gewöhnliche Reloads und werden beim Neustart zurückgesetzt. Der Wartezähler folgt dem Request-Cleanup. Synchrone Operationen und Löschungen des Core-Cache-Managers sind nicht in Hintergrund-Löschsummen enthalten. Bytes sind Dateilängenschätzungen, keine Dateisystemblöcke und kein Beleg für freigegebenen Plattenplatz: offene Leser und gleichzeitige Schreiber können das Ergebnis ändern. Teilergebnisse eines Durchlaufs zählen mit; Ergebnisse abgestürzter Worker können fehlen. Die Metriken sind kein Audit-Protokoll.

HIT/MISS berücksichtigt nur Hauptanfragen mit nativer Cache-Entscheidung. Fehlender Upstream, Cache-Status null sowie BYPASS, EXPIRED, STALE, UPDATING und REVALIDATED zählen nicht zu diesem Verhältnis. Normale ungecachte Anfragen werden nicht zu MISS. Ein Status-Endpunkt kann auch ohne Hintergrund-Purge eine SHM-Zone anlegen. Auf 32-Bit-Systemen gilt das Warteschlangenalter für Intervalle unter etwa 24,9 Tagen; negative vorzeichenbehaftete Zeitdifferenzen werden als null ausgegeben.

## `cache_purge_traffic_class`

```
Syntax:  cache_purge_traffic_class $variable name [name [name]];
Default: nicht konfiguriert
Context: http
```

Teilt die `responses.hit`- und `responses.miss`-Zähler nach Verkehrsklasse auf. Der Variablenwert wird für jede gezählte Hauptanfrage in der Log-Phase aktualisiert und gelesen; dadurch werden auch nicht cachebare Variablen wie `$upstream_http_*` nach Empfang der Upstream-Header berücksichtigt. Die Klassifizierung kann über `map`, `geo`, Header oder Client-Adresse erfolgen.

Nicht passende Werte fließen nur in die Gesamtzähler ein. Die Klassenwerte sind daher Teilmengen von `responses.hit` und `responses.miss`. Der Vergleich ist exakt und groß-/kleinschreibungssensitiv; gezählt werden nur Hauptanfragen mit einer nativen HIT- oder MISS-Entscheidung.

Der erste Parameter muss eine einzelne Variable (`$variable` oder `${variable}`) sein. Namen müssen 1 bis 32 Zeichen lang und eindeutig sein; erlaubt sind Buchstaben, Ziffern, `_` und `-`. Die Direktive darf einmal vorkommen und höchstens drei Namen enthalten. Ohne `cache_purge_queue_status`-Location wird eine Warnung protokolliert.

Die Shared-Memory-Zone reserviert drei Klassenslots, die Reloads überdauern. Umordnung und Entfernen eines Namens verschieben keine Zähler. Benötigt eine Konfiguration einen vierten unterschiedlichen Namen, wird der Reload abgelehnt; `nginx -t` erkennt diese Grenze nicht. Ein vollständiger NGINX-Neustart setzt die Slots zurück.
<a id="cache_purge_legacy_status"></a>

## `cache_purge_legacy_status`

```
Syntax:  cache_purge_legacy_status on | off;
Default: — (obsolete; ignored)
Context: http
```

Veraltete Direktive, die nur zur Konfigurationsmigration akzeptiert wird. Beide Werte erzeugen eine Warnung und werden ignoriert; entfernen Sie die Direktive. Ungültige Werte werden abgelehnt. Kein synchroner Treffer ergibt `200 no_match`, angenommene physische Bereinigung `202 accepted`, veröffentlichte Generationsinvalidierung `200 invalidated`. Die Umschaltung zwischen `412` und `404` entfällt. Siehe [HTTP-Vertrag](../HTTP_RESPONSES.md).

<a id="cache_purge_vary_aware"></a>

## `cache_purge_vary_aware`

```
Syntax:  cache_purge_vary_aware on | off;
Default: off
Context: http
```

Mit `on` durchsucht ein erfolgreicher exakter Purge nach dem Löschen der Primärdatei das Cache-Verzeichnis und entfernt verbleibende Dateien mit derselben `KEY:`-Zeichenfolge. Das erfasst `Vary`- und `gzip_vary`-Varianten, die an verschiedenen Pfaden liegen, aber einen logischen Schlüssel teilen. Das unmittelbar folgende Byte muss `\n` sein. Dadurch werden Schlüssel mit lediglich gemeinsamem Präfix nicht irrtümlich getroffen.

Standardmäßig deaktiviert, da jeder exakte Purge einen vollständigen Verzeichnisdurchlauf ergänzt. Für mehrere `Vary`-/`gzip_vary`-Darstellungen aktivieren. Der Durchlauf erfolgt auch bei bereits fehlendem Haupteintrag. Wildcard und `purge_all` erfassen Varianten ohnehin. Exakte Vary-Schlüssel beachten Groß-/Kleinschreibung und sind auf 511 Byte begrenzt; längere Schlüssel liefern vor jeder Löschung `400 invalid_selector`.

Die Generationsinvalidierung erfasst ohne diese Option alle Repräsentationen des logischen Schlüssels.

<a id="cache_purge_namespace"></a>

## `cache_purge_namespace`

```text
Syntax:  cache_purge_namespace <name> <size> <state-directory>;
Default: none
Context: http
```

Gruppiert logische Schlüssel mit gemeinsamen Invalidierungsregeln. Deklarieren Sie den Namensraum, bevor Sie ihn in `cache_purge_key` verwenden. Der Name muss 1–32 ASCII-Buchstaben, Ziffern, `_` oder `-` enthalten. Der Shared Memory muss mindestens acht Speicherseiten umfassen; diese Allokation ist von der Bereinigungswarteschlange getrennt, und die Deklaration eines Namensraums legt auch die Aufgabenwarteschlange an. Jeder Namensraum muss ein eigenes Zustandsverzeichnis verwenden: Eine doppelte Schreibweise wird zur Konfigurationszeit abgelehnt, und zwei Namensräume, die sich zu demselben Verzeichnis auflösen (über einen symbolischen Link oder einen Bind-Mount), brechen den Start mit einem Rollback ab. Eine Änderung von Größe, Pfad oder Name sowie das Hinzufügen oder Entfernen eines Namensraums erfordert einen vollständigen Neustart; ein Reload, der es versucht, wird abgelehnt, und die alte Konfiguration bedient weiter.

Das Zustandsverzeichnis bewahrt Epoche und Regeln des Namensraums über Neustarts. Es wird nur benutzt, solange der Master ihm vertrauen kann; siehe [Vertrauensanforderungen](#namespace-trust-requirements) und [degradierte und abgeschaltete Modi](#namespace-degraded-and-disabled-modes). Der Neustart-Vertrag selbst ist in [operations](OPERATIONS.de.md#the-clean-restart-contract) beschrieben.

<a id="namespace-state-directory-layout"></a>

### Aufbau des Zustandsverzeichnisses

Der Pfad wird zur Konfigurationszeit normalisiert: Wiederholte Trennzeichen fallen zusammen, abschließende Trennzeichen werden entfernt und `.`- oder `..`-Komponenten werden abgelehnt, sodass der Lineage-Datensatz immer ein echter Nachbar des Verzeichnisses ist. Unter POSIX legt der Master das Verzeichnis mit Modus `0700` an, wenn es fehlt, und registriert es nie bei den Pfaden, die NGINX an den Worker-Benutzer übergibt. Unter Windows wird es stattdessen über NGINX-Pfade angelegt.

| Datei | Eigentümer und Modus | Zweck |
|---|---|---|
| `<state-directory>/` | Master, `0700` | Verzeichnis; jede Datei darin wird relativ zu dem Deskriptor erreicht, den der Master beim Start verifiziert hat |
| `<state-directory>/<hex(name)>.state` | Master, `0600` | Snapshot aus Epoche, Zählern und Regeln; der Name ist der hexadezimal kodierte Namensraumname |
| `<state-directory>/<hex(name)>.running` | Master, `0600` | Dirty-Marker: vorhanden, solange ein Lauf aktiv ist oder nicht sauber beendet wurde |
| `<state-directory>/<10 Dezimalziffern>` | Master, `0600` | Epochen-Marker; wird mit `O_EXCL` angelegt und vor der Nutzung einer neuen Epoche mit fsync gesichert |
| `<state-directory>/.lock` | Master, `0600` | Exklusives Linux-Open-File-Description-Schreibschloss des lebenden Masters |
| `<state-directory>.p4-lineage` | Master, `0600` | Vertrauenswürdiger Lineage-Datensatz im übergeordneten Verzeichnis |
| `/var/lib/ngx-cache-purge/<sha1-hex des Zustandspfads>.lease` | Master, `0600` | Vorbereitetes Restore-Lease im Kontrollverzeichnis des Moduls |

Die beiden Dateien außerhalb des Zustandsverzeichnisses werden nicht über diesen Deskriptor erreicht. Der Lineage-Datensatz wird unter seinem absoluten Pfad geöffnet, aber erst nachdem das übergeordnete Verzeichnis des Zustandsverzeichnisses die Master-privat-Prüfung bestanden hat, mit `O_NOFOLLOW`, und per `fstat` geprüft (eine reguläre, dem Master gehörende Datei mit genau einem Link, ohne Berechtigungen für Gruppe oder andere, mit genau der Datensatzlänge). Das Lease ist auf dieselbe Weise geschützt, nachdem das Kontrollverzeichnis seine Vertrauensprüfung bestanden hat.

Das Kontrollverzeichnis `/var/lib/ngx-cache-purge` wird bei der ersten Nutzung mit Modus `0700` angelegt, ist vom Zustandsverzeichnis unabhängig und muss auf dem lokalen Host des Masters liegen. Halten Sie das Zustandsverzeichnis außerhalb von Cache- und temporären Verzeichnissen und bewahren Sie es auf, solange der Cache existieren kann. Bewahren Sie insbesondere die Epochen-Marker auf: Sie verhindern, dass ein späterer Kaltstart eine Epoche zieht, die ältere Cache-Dateien noch tragen.

<a id="namespace-trust-requirements"></a>

### Vertrauensanforderungen

Vertrauen wird beim Start aus den tatsächlichen Privilegien entschieden, nie aus einem Etikett wie „rootless“:

- **Verschiedene Benutzer.** Der Master und seine Worker müssen als verschiedene Benutzer laufen. Ein Master ohne root kann keinen Benutzer wechseln, seine Worker teilen daher immer seine UID; ein root-Master mit `user root` ebenso. In einer Same-UID-Bereitstellung kann ein Worker den Snapshot, die Epochen-Marker und ihre Prüfsummen fälschen, daher stellt der Namensraum nie etwas wieder her und veröffentlicht keinen Snapshot. Er läuft nur dann nicht persistent (eine frische Zufalls-Epoche im Arbeitsspeicher, Invalidierung im Arbeitsspeicher, kein wiederherstellbarer Zustand wird geschrieben), solange der vertrauenswürdige Lineage-Datensatz widerrufen werden kann, d. h. solange das übergeordnete Verzeichnis des Zustandsverzeichnisses master-privat ist; sonst wird der Cache abgeschaltet und Anfragen werden durchgereicht. Die Ursache ist in beiden Fällen `same-uid`, mit `persistence: "degraded"` oder `"disabled"`. Es gibt kein Opt-in.
- **Zustandsverzeichnis.** Gehört dem Benutzer, der den Master ausführt, und ist weder für Gruppe noch andere schreibbar. Der Master öffnet es, ohne einem symbolischen Link zu folgen, zeichnet Gerät und Inode auf und verankert jede spätere Operation an seinen Dateien an diesem Deskriptor; andere Berechtigungsbits werden auf `0700` verschärft. Ein Verstoß degradiert den Namensraum (`state-directory`); Eigentümer und Modus korrigieren und neu starten. Ein Verzeichnis, das eine ältere Version dem Worker-Benutzer gehörte, einmal an den Master-Benutzer zurückgeben, z. B. `chown <master-user> <state-directory> && chmod 0700 <state-directory>`. Eingehängte Datenträger, die Eigentümer neu abbilden, brauchen dieselbe Eigentümerschaft, wie sie der Master sieht.
- **Übergeordnetes Verzeichnis.** Das übergeordnete Verzeichnis des Zustandsverzeichnisses enthält den Lineage-Datensatz und muss dem Master gehören und weder für Gruppe noch andere schreibbar sein. Sonst kann die automatische Wiederherstellung nie widerrufen werden, und der Cache des Namensraums wird abgeschaltet (`parent-directory`), anstatt einen Zustand auszuliefern, dem nicht zu vertrauen ist.
- **Kontrollverzeichnis.** `/var/lib/ngx-cache-purge` und sein übergeordnetes Verzeichnis müssen dem Master gehören und weder für Gruppe noch andere schreibbar sein. Der Lauf muss dort ein RUNNING-Lease veröffentlichen, bevor er seine erste Mutation akzeptiert; kann er es nicht, wird der Cache abgeschaltet (`control-directory`).
- **Sperrdatei.** `.lock` muss eine reguläre, dem Master gehörende Datei ohne harte Links und ohne Rechte für Gruppe oder andere sein; alles andere degradiert den Namensraum (`state-lock`).
- **Vorfahren.** Der Kontrollpfad, der Zustandspfad, ihre übergeordneten Verzeichnisse und jeder relevante Vorfahre müssen während der gesamten Lebensdauer des Caches nicht durch einen Angreifer beschreibbar bleiben. Ein vollständig kompromittierter gewöhnlicher Worker darf keinen Pfad erhalten, um sie zu beschreiben.
- **Regeln im gemeinsamen Speicher.** Epoche, Generation-Zähler und Regel-Trie liegen im gemeinsamen Speicher, den jeder Worker beschreiben kann. Der Master schreibt sie beim Herunterfahren so in den Snapshot, wie sie gerade sind, und kann einen legitimen PURGE nicht von einer Änderung unterscheiden, die ein kompromittierter Worker vorgenommen hat. Die Anforderungen oben schützen daher die persistenten Dateien, nicht ihren Inhalt. Setzen Sie den Zustand nach jeder Worker-Kompromittierung zurück (siehe [Migrationsanleitung](MIGRATION.de.md#resetting-and-recovering-namespace-state)); andernfalls schreibt der nächste saubere Shutdown alles, was der Worker dort geändert hat, in den persistenten Zustand, und der nächste Start stellt es als vertrauenswürdig wieder her.

Der Code lehnt aktuell nicht vertrauenswürdige Pfade ab und bedient degradiert oder abgeschaltet. Er erkennt keinen historischen Rollback: Ein Snapshot-und-Datensatz-Paar, das von einem master-gleichwertigen Angreifer neu geschrieben wurde, oder ein kompletter Zustand, der außerhalb der angenommenen Grenze zurückgerollt wurde, fällt nicht auf, und die automatische Wiederherstellung vertraut einem Pfad wieder, sobald seine Berechtigungen richtig aussehen. Eine Berechtigungsreparatur ist daher kein Wiederherstellungsverfahren; setzen Sie nach einem solchen Verstoß den Zustand zurück oder konfigurieren Sie einen wirklich frischen Zustandspfad (siehe [Migration](MIGRATION.de.md#resetting-and-recovering-namespace-state)). Ein nicht zurückrollbarer Vertrauensanker liegt außerhalb des Umfangs dieses Moduls.

<a id="namespace-degraded-and-disabled-modes"></a>

### Degradierte und abgeschaltete Modi

Persistenzprobleme stoppen NGINX nie, mit einer engen Ausnahme, die kein Persistenzproblem ist: Kann die Signal-Maske des Masters nicht wiederhergestellt werden, nachdem für den Watchdog die Signale blockiert wurden, protokolliert der Prozess `[emerg]` und beendet sich mit Status 2 (siehe [Betrieb](OPERATIONS.de.md#shutdown-early-and-final-snapshots)). Jeder Namensraum meldet seinen Modus in der [Statusantwort](#cache_purge_queue_status): Ein gesunder Namensraum zeigt keines der Felder; sonst ist `persistence` `degraded` oder `disabled`, und `degraded_reason` nennt die Ursache.

| `degraded_reason` | Auslöser | Wirkung |
|---|---|---|
| `same-uid` | Master und Worker teilen eine UID | Stellt nie etwas wieder her und veröffentlicht keinen Snapshot; solange der Lineage-Datensatz widerrufen werden kann, nicht persistent mit einer frischen Epoche im Arbeitsspeicher, sonst Cache abgeschaltet bei unveränderter Ursache |
| `state-directory` | Das Zustandsverzeichnis kann nicht angelegt oder geöffnet werden, ist kein Verzeichnis, oder Eigentümer bzw. Modus sind falsch; oder ein Dirty-Marker oder Epochen-Marker konnte nicht angelegt oder als dauerhaft erwiesen werden | Nicht persistent; Cache abgeschaltet, wenn ein Marker nicht als dauerhaft erwiesen werden konnte |
| `state-lock` | Kein OFD-Lock-Backend auf dieser Plattform, oder die Sperrdatei ist keine vertrauenswürdige reguläre, dem Master gehörende Datei mit genau einem Link | Nicht persistent. Ein Windows-Build meldet diese Ursache nie: Vorprüfung und Sperrschritt sind herauskompiliert, und der Namensraum wird als aktiv gemeldet, ohne je wiederherzustellen (siehe [Plattformumfang](OPERATIONS.de.md#trust-model)) |
| `lock-contention` | Ein anderer lebender Master hält das Zustandsschloss (Binär-Upgrade, zweiter Container) | Cache für die restliche Lebensdauer dieses Masters abgeschaltet; Anfragen werden durchgereicht; nur ein vollständiger Neustart schaltet ihn wieder ein (siehe [Migrationsanleitung](MIGRATION.de.md#binary-upgrade)) |
| `no-entropy` | Der CSPRNG des Betriebssystems lieferte keine Zufälligkeit | Cache abgeschaltet; Anfragen werden durchgereicht |
| `parent-directory` | Das übergeordnete Verzeichnis des Zustandsverzeichnisses ist nicht master-privat | Cache abgeschaltet; Anfragen werden durchgereicht; ein Dirty-Marker bleibt zurück, damit eine spätere Berechtigungsreparatur den alten Snapshot nicht wiederherstellen kann |
| `control-directory` | Ein RUNNING-Lease konnte nicht im Kontrollverzeichnis veröffentlicht werden | Cache abgeschaltet; Anfragen werden durchgereicht |
| `snapshot-io` | Eine Speicher-Allokation schlug fehl, während ein Snapshot, der die Lease- und Lineage-Prüfungen bestanden hatte, in den Arbeitsspeicher geparst wurde | Nicht persistent. Ein Snapshot, der eine Link-, Eigentümer-, Modus-, Längen-, Format- oder Prüfsummenprüfung nicht besteht, wird stattdessen mit einem `[warn]` abgelehnt und kalt gestartet und erzeugt diese Ursache nie; kein Test deckt sie ab |
| `watchdog` | Der Shutdown-Watchdog konnte nicht angelegt oder neu gestartet werden | Nicht persistent: Weder ein früher noch ein endgültiger Snapshot wird geschrieben, und der nächste Start ist kalt; stattdessen Cache abgeschaltet, wenn der Lineage-Datensatz nicht widerrufen werden kann |

Jedes `degraded`-Ergebnis, beim Start oder durch eine Laufzeit-Degradierung, durchläuft vor dem Bedienen denselben Widerrufsschritt: Der Lauf vergiftet den Lineage-Datensatz; kann er das nicht — das übergeordnete Verzeichnis des Zustandsverzeichnisses ist nicht master-privat, oder der Datensatz kann nicht geschrieben werden —, wird der Cache stattdessen abgeschaltet und die Ursache bleibt. `same-uid`, `watchdog` und jede andere degradierte Ursache können daher auch mit `persistence: "disabled"` erscheinen. Im Modus `degraded` bedient und invalidiert der Namensraum aus dem Arbeitsspeicher: PURGE und REFRESH funktionieren weiter, es wird kein Snapshot geschrieben, und der nächste Start ist kalt. Im Modus `disabled` ist der Cache des Namensraums abgeschaltet: Das Modul fügt `$cache_purge_namespace_bypass` zu `proxy_cache_bypass` und `proxy_cache_no_cache` (und den FastCGI-, SCGI- und uWSGI-Pendants) jeder Location hinzu, die einen Namensraum mit einem Cache bindet; der Wert ist `1`, solange der Namensraum abgeschaltet ist, und jede Anfrage wird dann an den Origin durchgereicht, ohne Cache-Einträge zu lesen oder zu schreiben. PURGE und REFRESH antworten `500 cache_unavailable`. Der Origin sieht jede Anfrage, bis nginx neu gestartet wird. Ein beim Start entschiedener Modus bleibt für den gesamten Lauf, auch über Reloads: Ein Reload bewertet die Umgebung nie neu, sodass ein Namensraum mit gleicher UID, nicht vertrauenswürdigem Verzeichnis oder fehlender Entropie seinen Modus, seine Ursache und seine Arbeitsspeicher-Epoche behält und Snapshot-Schreibvorgänge oder Caching erst nach einem vollständigen Neustart wieder aufnimmt.

<a id="namespace-restore-rotation-and-reset"></a>

### Wiederherstellung, Rotation und Zurücksetzen

Beim Start stellt der Master `<hex(name)>.state` nur wieder her, wenn all dies gilt: Es existiert kein Dirty-Marker; ein CLEAN-Lease im Kontrollverzeichnis nennt genau diesen Zustandspfad, diese Epoche, diese Serial und diese Baseline; das übergeordnete Verzeichnis ist master-privat; Snapshot und Lineage-Datensatz sind reguläre, dem Master gehörende Einzeldateien ohne Rechte für Gruppe oder andere; der SHA-1-Digest des Datensatzes über den vollständigen Snapshot und seine Kopfdaten stimmen; und der Snapshot besteht die vollständige Formatvalidierung in einem privaten temporären Modell, bevor ein gemeinsamer Zustand berührt wird. Ein Verstoß — auch mit neu berechneter CRC32 — wird laut mit dem benannten Vertrag abgelehnt, startet kalt mit einer frischen Epoche und stellt nie teilweise wieder her. Andernfalls startet der Namensraum kalt, bedient weiter und protokolliert eine `[warn]`, die die Wiederherstellung durch den Operator benennt. Ein Dirty-Marker bedeutet, dass der vorherige Lauf nicht committet hat: Die Epoche rotiert, sodass jeder vorhandene Cache-Eintrag unerreichbar wird, und invalidierte Einträge bleiben unerreichbar. Wenn beide exklusiven Epochen-Kandidaten mit vorhandenen Markern kollidieren, wird der Cache abgeschaltet, anstatt unter einer kollidierenden Epoche zu cachen.

Der Snapshot erkennt Beschädigung mit einer CRC32, aber keine Fälschung; der SHA-1 des Lineage-Datensatzes bindet den vollständigen Snapshot, sodass ein ersetzter Rumpf nicht passieren kann, solange der Datensatz vertrauenswürdig ist. Beides ist keine Authentifizierung gegen einen Same-UID-Schreiber: Diese Bereitstellung persistiert nie, und ein master-gleichwertiger Angreifer liegt außerhalb der Grenze. Ein degradierter Lauf widerruft die automatische Wiederherstellung, bevor er bedient, indem er den Lineage-Datensatz vergiftet (ein Datensatz, der Wiederherstellung nie autorisiert); kann er das nicht, wird der Cache abgeschaltet. Das Modul löscht weder den Snapshot noch den Lineage-Datensatz.

Die Zurücksetzungsgrenze ist einheitlich: Das Löschen nur der Zustandsdateien oder nur des Leases stellt den alten Snapshot nie wieder her (der abgelehnte Lauf startet kalt, und warme Neustarts setzen nach seinem eigenen sauberen Commit wieder ein); das Löschen der Zustandsdateien und des Lease-Datensatzes oder ein wirklich frischer Zustandspfad setzt sofort alles zurück. Das Verfahren steht in der [Migration](MIGRATION.de.md#resetting-and-recovering-namespace-state).

### Herunterfahren

Der Neustart-Vertrag ist in [operations](OPERATIONS.de.md#the-clean-restart-contract) dokumentiert: ein begrenzter, best-effort-früher Snapshot in einem Vordergrund-Master oder im Ein-Prozess-Modus, ein endgültiger Snapshot beim Master-Exit und kein Versprechen für ein beliebiges SIGKILL. `nginx -t` und `nginx -T` validieren nur die Konfiguration: Sie sperren nicht, stellen nicht wieder her, rotieren nicht, legen nichts an und entfernen nichts und starten den Watchdog nicht.

Ein Snapshot, dessen Regeln nicht in die konfigurierte Shared-Memory-Zone passen, lässt den Namensraum persistent, rotiert die Epoche, sodass jeder vorhandene Cache-Eintrag invalidiert wird, und protokolliert einen `[alert]`; erhöhen Sie `cache_purge_namespace` und starten Sie nginx neu. Ein Regel-Allokationsfehler zur Laufzeit setzt den Namensraum zurück und liefert `507 namespace_full` (`refresh_namespace_full` für REFRESH).

<a id="cache_purge_key"></a>

## `cache_purge_key`

```text
Syntax:  cache_purge_key <namespace> "<logical-key-expression>";
Default: none; inherited when configured
Context: http, server, location
```

Bindet die Location an einen vorhandenen Namespace und stellt `$cache_purge_key` bereit. Den vollständigen `proxy_cache_key`, `fastcgi_cache_key`, `scgi_cache_key` oder `uwsgi_cache_key` auf diese Variable setzen, auch in separaten PURGE-Locations. Weicht der ausgewertete native Schlüssel ab, endet PURGE mit `500`, statt strenge Invalidierung vorzutäuschen. `$cache_purge_key` darf nicht in seinem eigenen logischen Ausdruck vorkommen. Logische Schlüssel sind höchstens 8096 Bytes lang. Ein PURGE, dessen Ausdruck zu einer leeren Zeichenfolge expandiert (z. B. `"$arg_v"` ohne das Argument), wird mit `400 empty_selector` abgelehnt; nur `*` und `purge_all` wählen den gesamten Namespace aus. Alle Anfragen mit leerem Ausdruck teilen sich außerdem einen Cache-Eintrag; nehmen Sie daher einen nicht leeren Teil wie die URI in den Ausdruck auf. Nur beteiligte Locations binden, wenn andere Legacy-Semantik brauchen; ein `off` zum Aufheben einer geerbten Bindung existiert nicht.

<a id="proxy_cache_refresh"></a>

## `proxy_cache_refresh`

```text
Syntax:  proxy_cache_refresh <zone> "<native-key-expression>";
Default: off
Context: location
```

Erzeugt einen expliziten REFRESH-Endpunkt nur für Hauptrequests; andere Methoden erhalten `405`. Er benötigt eine `cache_purge_key`-Bindung, `$cache_purge_key` als nativen Ausdruck und ein Refresh-Profil. Der logische Schlüssel wählt exakte Treffer, ein abschließendes `*` als Präfix oder `*` für den Namespace dieses Cache-Pfads. Die Location mit Core-Zugriffs-/Authentifizierungsregeln schützen. REFRESH unterstützt nur Proxy-Caches; PURGE unterstützt weiterhin alle vier Protokolle.

<a id="cache_purge_refresh_profile"></a>

## `cache_purge_refresh_profile`

```text
Syntax:  cache_purge_refresh_profile <internal-uri> <logical-key-prefix>;
Default: none
Context: location
```

Ordnet eine bekannte Repräsentation einer wörtlichen internen Proxy-Location zu. Nach Entfernen des exakten, groß-/kleinschreibungssensitiven Präfixes muss eine mit `/` beginnende Origin-URI übrig bleiben; Query und Escapes bleiben erhalten. Das Modul errät keinen Host und sucht nicht nach `://` im Schlüssel. Das Ziel benötigt `internal`, Cache aus, Weiterleitung von Request-Headern/-Body aus, HEAD, einen nichtleeren wörtlichen Host und wörtliche Repräsentationsheader. Die bedingten Header müssen exakt `$cache_purge_refresh_etag` bzw. `$cache_purge_refresh_last_modified` verwenden. `$cache_purge_refresh_uri` liefert die URI an `proxy_pass`. Diese drei seiteneffektfreien Variablen gelten nur für Probes. Preaccess prüft auch interne Weiterleitungen. Der Administrator muss die Identität von Origin-Repräsentation und Cache-Schlüssel sicherstellen; Vary-Einträge werden mangels ursprünglicher Request-Header übersprungen.

In der Probe-Location `proxy_intercept_errors off` setzen; geerbtes Intercepting wird abgelehnt, damit Origin-Fehler nicht zu invalidierendem Erfolg umgeschrieben werden.

<a id="cache_purge_refresh_timeout"></a>

## `cache_purge_refresh_timeout`

```text
Syntax:  cache_purge_refresh_timeout <time>;
Default: 10s
Context: http, server, location
Range:   1ms .. 1h
```

Begrenzt neue Scan-/Probe-Aufträge einer REFRESH-Seite einschließlich Wartezeit auf den Worker-Scanner. Nach Ablauf startet keine neue Arbeit und die Antwort ist unvollständig. Ein laufender HEAD endet unter Core-`proxy_connect_timeout`, `proxy_send_timeout` und `proxy_read_timeout`; diese explizit setzen. Dies ist keine harte Antwortfrist und unterbricht keinen Dateisystemaufruf. Disconnect und Graceful Shutdown stoppen weitere Aufträge; Speicher aktiver Threads bleibt bis zum nativen Abschluss erhalten.

<a id="cache_purge_refresh_batch"></a>

## `cache_purge_refresh_batch`

```text
Syntax:  cache_purge_refresh_batch <number>;
Default: 32
Context: http, server, location
Range:   1 .. 256
```

Legt fest, wie viele passende Einträge eine REFRESH-Seite vor der Antwort sammelt. Eine Seite beginnt ihre Suche immer im Cache-Wurzelverzeichnis; ein Selektor über viele Einträge wird daher auf mehrere Seiten verteilt, und die noch offenen Verzeichnisse werden auf jeder Seite erneut durchlaufen. Ein größerer Batch senkt die Seitenzahl und damit die wiederholte Traversierung, erhöht aber den Speicherbedarf pro Anfrage linear.
