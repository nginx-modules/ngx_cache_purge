# ngx_cache_purge

[README](README.de.md) · [Direktiven](DIRECTIVES.de.md)

<a id="execution-model"></a>

## Ausführungsmodell

Ein **Auftrag** ist eine Platzhalter- oder `purge_all`-Operation. Eine **Gruppe** umfasst die Aufträge, die ein Worker vor einer Drosselungspause bearbeitet. Ein **Schritt** ist ein begrenzter Abschnitt eines inkrementellen Verzeichnisdurchlaufs; ein Auftrag kann viele Schritte benötigen.

Mit Generationsschlüsseln fasst ein physischer Durchlauf je Cache-Pfad und Namespace alle angenommenen Invalidierungen zusammen. REFRESH-Seiten sind eigene HTTP-Operationen, keine PURGE-Aufgaben.

Ein Namensraum fasst Schlüssel mit gemeinsamen Invalidierungsregeln zusammen. Seine Epoche, die Generationszähler und die Regeln liegen im Shared Memory. Ein vollständiger Neustart würde jeden Schlüssel auf Generation 1 zurücksetzen und jede vorhandene Cache-Datei unerreichbar machen, daher kann das Modul sie in einem Zustandsverzeichnis persistieren und beim nächsten Start wiederherstellen — aber nur, wenn der persistierte Zustand nachweislich vertrauenswürdig ist. Ein Namensraum, der über mehrere Cache-Pfade geteilt wird, teilt die Invalidierung, während die Bereinigung nur den angesprochenen Pfad betrifft. Siehe [Leistungsabstimmung](#performance-tuning) vor der Bereitstellung.

| Anfrage und Konfiguration | Dateidurchlauf | HTTP-Abschluss |
|---|---|---|
| Legacy: exakter Schlüssel, mit oder ohne Vary-Abgleich | Anfrage-Worker; Vary ergänzt einen Verzeichnisdurchlauf | Nach der Operation |
| Platzhalter oder `purge_all`, Hintergrundwarteschlange aus | Synchroner Durchlauf im Anfrage-Worker | Nach dem Durchlauf |
| Hintergrundauftrag, ausgewählter Pool | Höchstens ein Pool-Auftrag je Worker gleichzeitig | `202` nach Aufnahme |
| Hintergrundauftrag ohne nutzbaren Thread-Pool | Inkrementelle Schritte in der Worker-Event-Loop | `202` nach Einreihung |
| Kapazität oder Speicher erschöpft | Anfrage wartet auf Aufnahme; kein eigener Dateidurchlauf | `202` nach Aufnahme |
| Generations-PURGE, jede Schlüsselform | Verzögerter Namespace-Durchlauf; kein Cache-Open/Unlink im Request | `200 invalidated` nach Veröffentlichung und Aufnahme |
| REFRESH-Endpunkt | Begrenzter Scan und bis zu 32 serielle HEAD-Probes | `200` JSON mit Abschluss- und Fortsetzungsfeldern |

Zeilen ohne Generationsschlüssel beschreiben Legacy-Verhalten. Ein auf Kapazität wartender Generationsrequest liefert nach Aufnahme `200`, nicht `202`.

Ein inkrementeller Schritt endet nach höchstens 64 Verzeichnisiterationen oder sobald 5 ms verstrichene Zeit festgestellt werden. Übersprungene Einträge und Verzeichnisenden zählen mit. Ein einzelner Dateisystem-Systemaufruf kann dadurch nicht zeitlich begrenzt werden.

Für Dateioperationen in Hintergrundthreads mit `--with-threads` bauen und einen Core-Pool im **main**-Kontext außerhalb von `http` definieren:

```nginx
thread_pool default threads=2;
```

`cache_purge_thread_pool <name>` wählt einen benannten Pool in `http`, `server` oder `location`. Standard ist `default`; wird dieser Pool verwendet, aber nicht ausdrücklich deklariert, erstellt NGINX ihn mit seinen Standardwerten. Andere Namen müssen mit der Core-Direktive `thread_pool` deklariert werden. Die Auswahl wird vererbt; bei zusammengefassten Aufträgen bestimmt die erste angenommene Anfrage den Pool. Jeder Worker besitzt eigene Core-Pools. Bei Sättigung wird die Übergabe nach 10 ms erneut versucht; der Auftrag behält seinen Kapazitätsplatz. Ein voller Pool löst keinen synchronen Durchlauf aus. Ohne einkompilierte Thread-Unterstützung, unter Windows, im Einzelprozessmodus oder nach Entfernung des Pools eines alten Auftrags bei einem Reload wird der inkrementelle Cursor verwendet.

REFRESH verwendet den gewählten Pool für höchstens einen zusätzlichen Scanner pro Worker. Native HTTP-Subrequests laufen im Event Loop; der I/O-Thread greift nie auf ihren Zustand zu.

Strukturelle Änderungen an Warteschlange und Index verwenden den Slab-Mutex. Aufnahme und Hintergrund-Callbacks versuchen `trylock` und wiederholen bei Bedarf per Timer. Wartende **und laufende** Aufträge bleiben in einem Core-String-Rbtree je Cache-Pfad; vollständige Schlüsselvergleiche lösen Hash-Kollisionen auf. Indexoperationen benötigen `O(log Q)` für `Q` ausstehende Aufträge dieses Pfads; die Pfadsuche ist linear in der Anzahl registrierter Pfade. Native `ngx_queue_t`-Listen verwalten wartende und aktive Aufträge. Das erste Duplikat eines laufenden Auftrags fordert einen Wiederholungsdurchlauf an; weitere Duplikate werden damit zusammengefasst. Nach dem aktuellen Durchlauf kommt die Wiederholung ans Warteschlangenende. Ein späterer Purge geht damit nicht stillschweigend verloren. Fortlaufend neue Purges können weitere Durchläufe auslösen. Erst der endgültige Abschluss gibt den Kapazitätsplatz frei. Dateioperationen und Antwortformatierung laufen außerhalb der Sperre.

Der Rbtree dedupliziert ausschließlich physische Löschaufgaben. Generationsregeln liegen in begrenzten Byte-Tries einer eigenen SHM-Zone. Namespace-Durchläufe und Legacy-Schlüsselaufgaben haben unterschiedliche Indexidentitäten; REFRESH-Entscheidungen nutzen denselben Löschpfad.

Bei voller Warteschlange oder fehlgeschlagener Auftragsallokation wartet die HTTP-Anfrage mit einem 10-ms-Timer auf Aufnahme. Core-Handler erkennen Verbindungsabbrüche. Anfragen und Cleanup-Handler bleiben im zuständigen Worker; SHM enthält keine Anfragezeiger. Das Lesen der gesamten HTTP/2- oder HTTP/3-Verbindung wird nicht abgeschaltet. Warteschlangendruck erzeugt keine 429/503-Antworten; ein bereits eingelesener kurzer PURGE erzeugt nicht zwingend ein TCP Zero Window. Wartende Anfragen benötigen weiterhin Speicher und Verbindungen. Core-Zeitlimits und Aufnahmerichtlinien müssen zum Verbindungsbudget passen.

Angenommene Aufträge behalten Schlüssel, Pool-Namen und Schutzregeln für temporäre Pfade über gewöhnliche Reloads. Ein neueres Duplikat aktualisiert die Schutzregeln eines wartenden Auftrags oder seines nächsten Wiederholungsdurchlaufs. Das Abschalten neuer Hintergrundaufträge verwirft bereits angenommene Arbeit nicht. Ein Worker im Graceful Shutdown beendet den aktuellen Durchlauf und übernimmt keinen neuen Auftrag. Beim schnellen Beenden kommt ein unvollständiger inkrementeller Auftrag zurück in die Warteschlange; der Exit-Hook führt keinen vollständigen Dateidurchlauf aus. Für bereits übergebene Thread-Aufträge verwaltet der Core beim Abbau des Pools die Lebensdauer.

PID und Slot-Epoche kennzeichnen zugewiesene Aufträge. Worker prüfen bei der Wiederherstellung im Sekundenabstand höchstens 64 aktive Einträge und reihen Aufträge beendeter Besitzer erneut ein. Das stellt verwaiste Zuweisungen wieder her, ist aber kein transaktionales Journal. Ein Absturz während einer Listen- oder Slab-Änderung kann weiterhin Zustand beschädigen und einen Neustart erfordern. Unmittelbar vor dem Absturz ausgeführte Löschungen können in den Metriken fehlen. Wartende Aufträge und Wiederholungen benötigen einen laufenden Worker. Wenn vollständige Ausführung erforderlich ist, die Warteschlange vor dem Stoppen leeren lassen. Sie ist nicht dauerhaft gespeichert.

Das interne Warteschlangenlayout ist keine Upgrade-ABI. Beim Wechsel auf einen Build mit anderem Layout einen vollständigen Neustart durchführen und vorher nötigenfalls angenommene Aufträge abarbeiten lassen. Gewöhnliche Reloads desselben Builds verwenden die Zone erneut.

Löschen erfolgt nach bestem Bemühen. `202` bestätigt die Annahme, nicht die abgeschlossene Löschung. Ein beendeter Durchlauf ist kein atomarer Cache-Snapshot. Gleichzeitige Anfragen können während oder nach dem Durchlauf neue Einträge erzeugen; Dateifehler werden protokolliert. Platzhalter- und Gesamtdurchläufe entfernen Dateien, ohne jeden nativen Cache-Knoten synchron zu aktualisieren. Exakte und Vary-Operationen invalidieren passende Knoten.

Fehlgeschlagene Hintergrunddurchläufe werden nach 100 ms, 1 s und 10 s höchstens dreimal wiederholt. Wartende Wiederholungen behalten ihren Deduplizierungs-/Aufnahmeplatz, lassen aber andere Aufgaben passieren. Ein neuer PURGE setzt das Wiederholungsfenster zurück. Danach wird die Aufgabe mit Fehlermeldung beendet; `cleanup.exhausted` prüfen und nach Behebung des Speicherfehlers erneut purgen. Eine Generationsinvalidierung bleibt auch bei fehlgeschlagener physischer Bereinigung wirksam. Fehlende Dateien gelten als erwartete Rennen; ungültige Dateien werden übersprungen.

<a id="the-clean-restart-contract"></a>

### Der Neustart-Vertrag

Der Vertrag lautet: nur wiederherstellen, was vertrauenswürdig ist, sonst kalt starten, nie wieder aufleben lassen.

- **Kaltstart.** Ein Start, der keinen vertrauenswürdigen Snapshot findet, beginnt mit einer frischen zehnstelligen Epoche aus dem CSPRNG des Betriebssystems. Jede vorhandene Cache-Datei des Namensraums bleibt unerreichbar, bis sie wieder angefragt wird, sodass der Origin für den gesamten Namensraum MISS sieht, bis der Cache warm ist. Invalidierte Einträge kommen nie zurück: Ihre Dateien tragen die alte Epoche oder eine Generation unter der wiederhergestellten Baseline.
- **Warme Wiederherstellung.** Der Master stellt `<hex(name)>.state` nur wieder her, wenn all dies gilt: kein `<hex(name)>.running`-Dirty-Marker; ein CLEAN-Restore-Lease in `/var/lib/ngx-cache-purge`, das genau diesen Zustandspfad, diese Epoche, diese Serial und diese Baseline nennt; ein übergeordnetes Verzeichnis des Zustandsverzeichnisses, das dem Master gehört und weder für Gruppe noch andere schreibbar ist; ein Snapshot und ein Lineage-Datensatz, die reguläre, dem Master gehörende Dateien mit genau einem Link und ohne Rechte für Gruppe oder andere sind; ein Lineage-Datensatz, dessen SHA-1-Digest über die vollständigen Snapshot-Bytes und die Kopfdaten stimmt; und ein Snapshot, der die vollständige Formatvalidierung in einem privaten temporären Modell besteht, bevor ein gemeinsamer Zustand berührt wird. Jeder Fehler wird mit seiner Ursache protokolliert und der Namensraum startet kalt; nichts wird teilweise wiederhergestellt.
- **Nicht vertrauenswürdiger Zustand lebt nie wieder auf.** Ein degradierter Lauf widerruft die automatische Wiederherstellung, bevor er bedient, indem er den Lineage-Datensatz vergiftet; ein Lauf, der vor seiner ersten Mutation kein RUNNING-Lease veröffentlichen kann, cached gar nicht. Das Modul löscht weder den Snapshot noch den Lineage-Datensatz.
- **Keine sichere Epoche, kein Caching.** Wenn keine sichere Epoche festgelegt werden kann — keine Zufälligkeit des Betriebssystems, ein Zustandsverzeichnis, das nicht dauerhaft genutzt werden kann, ein zweiter lebender Master, der das Lock hält, ein nicht vertrauenswürdiger Lineage-Elternordner oder Kontrollordner — ist der Cache des Namensraums abgeschaltet und jede Anfrage wird an den Origin durchgereicht, bis nginx neu gestartet wird. Es gibt keinen Fallback auf einen vorhersagbaren Zähler.
- **Persistenz stoppt nginx nie.** Jeder der obigen Fälle wird protokolliert und in der [Statusantwort](DIRECTIVES.de.md#cache_purge_queue_status) als `persistence: degraded` oder `disabled` mit einem `degraded_reason` angezeigt; siehe die [Ursachentabelle](DIRECTIVES.de.md#namespace-degraded-and-disabled-modes).

<a id="shutdown-early-and-final-snapshots"></a>

### Herunterfahren: frühe und endgültige Snapshots

| Bereitstellung | Was bei SIGTERM/SIGQUIT passiert | Nach einem erzwungenen Kill |
|---|---|---|
| Master im Vordergrund (`daemon off`, zum Beispiel ein Container, der nginx im Vordergrund ausführt) und Ein-Prozess-Modus | Ein dem Master gehörender Watchdog-Thread beobachtet das Herunterfahren und nimmt einen begrenzten, best-effort-frühen Snapshot auf, während die Worker noch beendet werden; der endgültige Master-Exit committet erneut | Das frühe CLEAN überlebt, wenn es abgeschlossen wurde; sonst bleibt der Dirty-Marker und der nächste Start ist kalt |
| Standard `daemon on` | Das Modul startet in einem Daemon-Master absichtlich keinen Watchdog, daher wird kein früher Snapshot genommen; nur der endgültige Master-Exit committet. Bei einem Reload hängt es sich nur an, solange ein Watchdog-Thread einer früheren Inkarnation noch läuft | Der nächste Start ist kalt |

Der frühe Snapshot ist begrenzt: höchstens 50 Versuche etwa 100 ms auseinander (ungefähr fünf Sekunden), keine unbegrenzte Wiederholung und keine Datei-I/O im Signal-Handler. Der erste Versuch markiert den Namensraum als draining: jede spätere PURGE- oder REFRESH-Invalidierung wird abgelehnt und protokolliert, und der Client erhält keine Erfolgsantwort, sodass keine Mutation dem Snapshot folgen kann, der den Dirty-Marker entfernt.

Beide Snapshots verwenden eine Veröffentlichungsreihenfolge: Snapshot → vertrauenswürdiger Lineage-Datensatz → CLEAN-Lease → Entfernen des Running-Markers mit seinem Verzeichnis-fsync. Jedes Fenster — Schreiben, fsync, close, rename, Verzeichnis-fsync, Veröffentlichen von Lineage oder Lease, Entfernen des Markers — verhält sich fail-closed: Der Dirty-Marker bleibt oder wird wiederhergestellt, und eine fehlgeschlagene Veröffentlichung meldet nie einen sauberen committeten Zustand.

| Früher Snapshot | Endgültiger Snapshot | Ergebnis für den nächsten Start |
|---|---|---|
| ok | ok | normaler CLEAN-Neustart |
| ok | fail | das frühe CLEAN bleibt; der Dirty-Marker wird nicht neu angelegt |
| fail | ok | der endgültige Snapshot deckt es ab |
| fail | fail | kein vertrauenswürdiges CLEAN; der nächste Start rotiert die Epoche |

Eine veraltete `<hex(name)>.*.tmp`, die ein Absturz hinterlässt, wird beim nächsten Boot unter dem Zustands-Lock aufgeräumt. Ein beliebiger SIGKILL ist von keinem Versprechen abgedeckt: Ein Kill während eines Snapshots hinterlässt höchstens eine temporäre Datei und den Dirty-Marker, und der nächste Start ist kalt. Nur die getesteten Commit-Punkte und Fehlerzeitpunkte verhalten sich fail-closed.

`nginx -t` und `nginx -T` erzeugen nie einen Watchdog, registrieren keine atfork-Handler und schreiben keinen persistierten Zustand. Ein Reload behält den Namensraumzustand im Shared Memory, der Master behält seine Deskriptoren, neue Worker und Cache-Helfer schließen ihre geerbten Deskriptoren wieder, und in einem Lauf mit Watchdog (Vordergrund-Master oder Einzelprozessmodus) wird der neueste Zyklus an ihn veröffentlicht. Eine Laufzeit-Degradierung, zum Beispiel ein Watchdog, der nach einem Fork nicht neu gestartet werden kann, widerruft die Wiederherstellung für den Rest des Laufs: Sie degradiert den Namensraum oder schaltet seinen Cache ab, wenn der Lineage-Datensatz nicht widerrufen werden kann, und in beiden Fällen wird für ihn kein früher und kein endgültiger Snapshot mehr geschrieben.

Eine enge Ausnahme von „Persistenz stoppt nginx nie": Der Master blockiert alle Signale nur um die Erzeugung des Watchdog-Threads und stellt die vorherige Maske immer wieder her. Kann die Maske nach einem begrenzten Wiederholungsversuch immer noch nicht wiederhergestellt werden, protokolliert der Prozess `[emerg]` und beendet sich mit Status 2, weil ein Ein-Prozess-nginx, der mit blockiertem TERM/HUP weiterliefe, nie wieder gestoppt oder neu geladen werden könnte. Das ist nicht wiederherstellbarer Prozesskontrollzustand, keine Richtlinie für Persistenzfehler; gewöhnliche Watchdog-Unverfügbarkeit degradiert weiterhin und bedient weiter.

<a id="mutation-commits-and-snapshots"></a>

### Mutations-Commits und Snapshots

Eine Generationsinvalidierung ist eine dauerhafte Sequenz, kein einzelner Speichervorgang: Sie beginnt unter dem Namensraum-Lock, erhöht die Serial, wendet die Regeländerung an (eine exakte oder Präfixregel oder den Reset des gesamten Namensraums), veröffentlicht die Generation, die die Regel für Lookups sichtbar macht, und committet. Der gemeinsame Zustand führt die Commit-Evidenz — `committed_serial`, `mutation_in_progress`, `poisoned`, sichtbar in der [Statusantwort](DIRECTIVES.de.md#cache_purge_queue_status) — und jeder Snapshot konsultiert sie vor der Veröffentlichung: Solange eine Mutation unvollendet ist, darf kein Snapshot sauber veröffentlichen. Der frühe Versuch lehnt nur ab; der endgültige Versuch lehnt ab und verriegelt `poisoned`, weil die Worker weg sind und unvollendete Evidenz einen toten Mutator bedeutet. Ein Worker, der zwischen den dauerhaften Schritten getötet wird, hinterlässt daher Evidenz, die den Dirty-Marker an Ort und Stelle hält, und der nächste Start rotiert die Epoche, statt je einen invalidierten Eintrag zu widerrufen.

Die Schritte holen sich das Namensraum-Lock zwischen ihnen erneut, sodass ein mitten in der Mutation getöteter Worker das Lock freigibt, statt den Namensraum festzufahren. Ein Festschieben liegt absichtlich außerhalb des Bereichs: nginx-Mutexe für gemeinsame Zonen sind nicht robust, sodass ein Prozess, der getötet wird, während er das Aufnahme- oder Namensraum-Mutex hält, dieses Mutex bis zu einem vollständigen Neustart gesperrt lässt. Dieser Zustand wird nicht wiederhergestellt, und es wird nicht behauptet, dass er es würde; der Dirty-Marker lässt den nächsten Boot trotzdem fail-closed scheitern.

<a id="trust-model"></a>

### Vertrauensmodell

- **Tatsächliche Privilegien, keine Etiketten.** Vertrauen wird aus der effektiven UID des Masters und dem Worker-Benutzer der Core-Konfiguration entschieden. Ein Master ohne root kann den Benutzer nicht wechseln, sodass seine Worker immer seine UID teilen; ein root-Master mit `user root` ebenso. Ein Same-UID-Master und seine Worker haben keine getrennte Vertrauensdomäne, und es gibt kein Opt-in: Ein solcher Lauf stellt nie etwas wieder her und veröffentlicht keinen Snapshot. Er läuft nur dann nicht persistent (eine frische Epoche im Arbeitsspeicher, Invalidierung im Arbeitsspeicher, kein wiederherstellbarer Zustand wird geschrieben), solange der Lineage-Datensatz widerrufen werden kann, d. h. solange das übergeordnete Verzeichnis des Zustandsverzeichnisses dem Master gehört und weder für Gruppe noch andere schreibbar ist. Sonst wird der Cache abgeschaltet und Anfragen werden durchgereicht, mit der Ursache weiterhin `same-uid` und `persistence: "disabled"`. Ein vollständig kompromittierter gewöhnlicher Worker erhält keinen Kanal zu einem root-Master: Er hält nach `init_process` keinen Deskriptor in das Zustandsverzeichnis, kann nicht entsperren, was er nicht mehr hält, und kann das Lock nach dem Master-Exit nicht am Leben halten.
- **Geschützte Pfade.** Das Zustandsverzeichnis, sein übergeordnetes Verzeichnis (das den Lineage-Datensatz enthält), das Kontrollverzeichnis `/var/lib/ngx-cache-purge` und sein übergeordnetes Verzeichnis sowie jeder relevante Vorfahre müssen während der gesamten Lebensdauer des Caches nicht durch einen Angreifer beschreibbar bleiben. Der Code lehnt aktuell nicht vertrauenswürdige Pfade ab; er erkennt einen vollständigen Rollback, der außerhalb der angenommenen Grenze durchgeführt wurde, nicht und kann es auch nicht. Nach jeder solchen Verletzung muss der Operator den Zustand zurücksetzen oder einen neuen Pfad verwenden (siehe [Migrationsanleitung](MIGRATION.de.md#resetting-and-recovering-namespace-state)); eine Berechtigungsreparatur allein ist kein Wiederherstellungsverfahren, und ein nicht zurückrollbarer Vertrauensanker liegt außerhalb des Umfangs.
- **Lineage-Integrität, keine Authentifizierung.** Der Lineage-Datensatz bindet den vollständigen Snapshot mit einer SHA-1-Kette über einen einzigen Puffer. Er erkennt einen ersetzten oder zurückgerollten Rumpf, der von innerhalb des Zustandsverzeichnisses geschrieben wurde; er ist keine Authentifizierung gegen einen bösartigen Same-UID-Schreiber, der von vornherein nie einen wiederherstellbaren Namensraum erhält.
- **Was die Grenze nicht schützt: die Regeln selbst.** Regeln, Epoche und Generation-Zähler liegen im gemeinsamen Speicher, den jeder Worker beschreiben kann. Ein sauberer Shutdown persistiert sie so, wie sie gerade sind, und der Master kann einen legitimen PURGE nicht von einer Änderung unterscheiden, die ein kompromittierter Worker vorgenommen hat. Setzen Sie den Zustand nach jeder Worker-Kompromittierung zurück (siehe [Migrationsanleitung](MIGRATION.de.md#resetting-and-recovering-namespace-state)); andernfalls stellt der nächste Neustart die geänderten Regeln als vertrauenswürdig wieder her.
- **Linux-OFD-Locks.** Der Master nimmt ein exklusives Open-File-Description-Lock auf `<state-directory>/.lock` und behält die Zustandsverzeichnis- und Lock-Deskriptoren für den gesamten Lauf; Worker, Cache-Manager und Cache-Loader schließen nur geerbte Deskriptoren. OFD deckt nur das Sperren und die Lebensdauer der Open-File-Description ab und gibt keine weitergehende Plattformgarantie. Es gibt keinen Fallback auf ein Legacy-Prozesslock und keinen separaten Sperrprozess: Ohne das verankerte Deskriptor-Backend oder das OFD-Backend läuft der Namensraum nicht persistent. Ein zweiter lebender Master (Binär-Upgrade, zweiter Container) schaltet den Cache des Namensraums für die gesamte Lebensdauer dieses Masters ab, statt zwei Schreiber zu riskieren. Zur Laufzeit schaltet ihn nichts wieder ein, auch nicht nachdem der erste Master beendet wurde und das Lock freigegeben hat; nur ein Master, der erst startet, nachdem der vorherige beendet wurde, stellt normal wieder her (siehe [Migrationsanleitung](MIGRATION.de.md#binary-upgrade)).
- **Zurückbehaltene Deskriptoren.** Ein Worker, der vor dem Ablauf von `init_process` eine Kopie des geerbten Lock-Deskriptors behält, könnte das Lock nach dem Master-Exit am Leben halten. Das Lock bleibt dann gehalten, bis dieser Prozess verschwindet; ein Master, der inzwischen startet, findet es gehalten vor und läuft mit abgeschaltetem Cache (`lock-contention`) für seine gesamte Lebensdauer, sodass ein vollständiger Neustart weiterhin nötig ist. Dieses Fenster liegt vor der Verarbeitung jeder Anfrage, und die cgroup eines Containers räumt verbliebene Prozesse ab; eine Bereitstellung auf einem Host nimmt dies als Restrisiko hin.
- **Plattformbereich.** Persistenz ist für Linux mit dem deskriptorrelativen Backend und OFD-Locks implementiert. Auf anderen POSIX-Plattformen läuft ein Namensraum nicht persistent. Unter Windows werden die Vertrauensvorprüfung, der Sperrschritt, die Lineage- und Lease-Prüfungen und die Wiederherstellung auskompiliert, und Windows liegt außerhalb des unterstützten Persistenzvertrags. Wie gebaut kommt ein Windows-Namensraum daher als aktiv hoch, sein Statuseintrag zeigt kein `persistence`-Feld, dennoch wird nie etwas wiederhergestellt, während beim Shutdown weiterhin ein Snapshot geschrieben wird. Dies beschreibt den Build, kein unterstütztes Verhalten.
- **Ausschlüsse.** Gemeinsamer Zustand zwischen verschiedenen Modulversionen und Netzwerkdateisysteme liegen außerhalb der vertrauenswürdigen Garantie; ein Reload, der auf ein anderes Shared-State-Layout oder einen Snapshot einer anderen Formatversion trifft, wird abgelehnt, statt interpretiert zu werden.

<a id="origin-load"></a>

### Origin-Last

- Ein Kaltstart, aus welchem Grund auch immer (erster Start, unsauberer Shutdown, fehlgeschlagener oder nicht vertrauenswürdiger Snapshot, degradierter Lauf), ändert die Epoche: Jede vorhandene Cache-Datei des Namensraums wird unerreichbar und jede Anfrage ist am Origin ein MISS, bis der Cache wieder warm ist. Planen Sie Neustarts entsprechend und rechnen Sie mit Origin-Datenverkehr proportional zur Namensraumgröße.
- Ein abgeschalteter Namensraum leitet jede Anfrage an den Origin durch, bis nginx neu gestartet wird; das Modul schaltet zur Laufzeit nie zurück, sodass eine flatternde Umgebung den Cache nicht ein- und ausschalten kann.
- Eine warme Wiederherstellung behält Epoche und Regeln, aber der native Cache-Loader muss seinen eigenen Shared-Memory-Index noch von der Platte neu aufbauen, bevor HITs fortgesetzt werden. Das Modul verändert oder misst diesen Durchlauf nicht; für diese Implementierung gibt es keine Messung der HIT/MISS-Quote oder der Origin-Verstärkung nach einem Neustart.
- Ein Persistenzfehler beim Herunterfahren kann den frühen Snapshot um bis zu etwa fünf Sekunden verzögern, bevor der endgültige Snapshot läuft. Geben Sie dem Stop-Timeout dafür Spielraum; ein Kill, der eintrifft, bevor ein Snapshot abgeschlossen ist, lässt den nächsten Start kalt sein.

<a id="reading-cache-files"></a>

### Cache-Dateien im Generationsmodus lesen

Ein Cache-Browser, Preloader oder Nutzungsbericht kann die Generationsgültigkeit nicht allein aus Dateien ableiten: Nach einer Invalidierung können veraltete Dateien ohne Ersatz verbleiben. Die `KEY:`-Zeile einer Generationsdatei lautet `p4:<namespace>:<epoch>:<generation>:<logical key>`. Der [Status-Endpunkt](DIRECTIVES.de.md#cache_purge_queue_status) liefert den Namensraumzustand. Die aktuelle Generation eines Schlüssels ist `baseline`, sofern keine exakte oder Präfixregel sie erhöht hat; diese Regeln fehlen in der Antwort.

| Zustand des Namensraums der Datei | Ergebnis |
|---|---|
| Namensraum fehlt in der Liste | `unknown` |
| Epoche der Datei weicht von `epoch` ab | `stale` |
| Epoche stimmt überein; Dateigeneration liegt unter `baseline` | `stale` |
| Epoche stimmt überein; Generation ist mindestens `baseline`; `rules` ist `false` | `live` |
| Epoche stimmt überein; Generation ist mindestens `baseline`; `rules` ist `true` | `unknown` |

**live** bedeutet hier nur, dass die Datei gemäß der Namensraumgeneration nicht veraltet ist. Es bestätigt weder Inhaltsfrische noch TTL-Gültigkeit oder einen NGINX-Cache-HIT. Bei `namespaces_complete=false` bleiben zurückgegebene Einträge verwendbar; ausgelassene Namensräume gelten als unbekannt.

Eine Datei mit höherer Generation bei gleichem Namensraum, gleicher Epoche und gleichem logischen Schlüssel beweist, dass die Datei mit niedrigerer Generation veraltet ist: Die aktuelle Generation sinkt innerhalb einer Epoche nie. Andernfalls bleibt das Ergebnis unknown.

Status vor und nach dem Scan lesen und Einträge anhand des Namensraumnamens zuordnen. Aus dem Status abgeleitete Ergebnisse für einen Namensraum nur verwenden, wenn er in beiden Antworten vorkommt und `epoch`, `baseline` und `serial` unverändert sind. Fehlender oder geänderter Zustand macht dessen Ergebnisse ungültig. Epochen nur auf Gleichheit vergleichen. Diese Beobachtungen verhindern keine späteren Invalidierungen.

Eine leere Bereinigungswarteschlange beweist keine Gültigkeit. Ein vor der Invalidierung begonnener Request kann nach Abschluss der Bereinigung eine Datei der alten Generation schreiben. Sie bleibt bis zu einer späteren Bereinigung oder zur Verdrängung durch den nativen Cache bestehen. Die Bereinigung betrifft außerdem nur den Cache-Pfad der PURGE-Location, während ein Namensraum mehrere Pfade umfassen kann.

---

<a id="performance-tuning"></a>

## Leistungsabstimmung

Die drei Parameter steuern unterschiedliche Grenzen: `queue_size` begrenzt ausstehende Arbeit, `batch_size` gruppiert Aufträge pro Worker und `throttle_ms` legt Gruppenpausen fest. Anfragelatenz, Speicherkonkurrenz und Warteschlangenalter vor und nach Änderungen messen. Mehr Queue-Kapazität erhöht nicht den Abarbeitungsdurchsatz.

Diese Vorgaben sind Ausgangskonfigurationen, keine Aussagen zur Hardwareleistung. Die Spaltennamen lassen das gemeinsame Präfix `cache_purge_` weg.

| Last / Speicherbudget | `queue_size` | `batch_size` | `throttle_ms` |
|---|---:|---:|---:|
| Begrenzter Host oder Datenträger | 512 | 5 | 25ms |
| Allgemeiner Ausgangspunkt | 2048 | 20 | 10ms |
| Schneller Speicher mit gemessener Reserve | 8192 | 50 | 5ms |
| Kurze Lastspitzen bei vorsichtiger Hintergrundverarbeitung | 8192 | 5 | 50ms |

Die allgemeine Vorgabe lautet beispielsweise:

```nginx
cache_purge_background_queue on;
cache_purge_queue_size        2048;
cache_purge_batch_size        20;
cache_purge_throttle_ms       10ms;
```

Eine größere Queue kann Lastspitzen aufnehmen; dauerhaft höhere Ankunfts- als Abschlussraten füllen sie dennoch. Zusätzlichen Bedarf näherungsweise als `max(0, arrival_rate - completion_rate) * burst_seconds` Aufträge berechnen, anhand gemessener Aufträge/s nach Deduplizierung. Reserve für unterschiedliche Auftragsdauer und vorhandenen Rückstau lassen. Aufnahme-Wartezeit erhöht offene Anfragen und Verbindungen; bei gesättigtem Speicher deren RAM- und FD-Budget berücksichtigen.

<a id="memory-sizing"></a>

### Speicherbemessung

Die konfigurierte Zonengröße wird aus den nativen Strukturgrößen berechnet:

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

| Bestandteil | Reservierter oder belegter Speicher |
|---|---|
| Auftragsreserve | `Q * S`, einschließlich Slab-Rundung sowie eingebetteter Schlüssel und Pool-Namen |
| Metriken eines Pfads | `R * NGX_MAX_PROCESSES` plus Ausrichtung; 192 KiB bei 192 Bytes Schrittweite und 1024 Slots |
| Queue-Steuerung | `H`, einschließlich Prozessbesitzer- und Epochenarrays |
| Pfadreserve | `M`, einschließlich Namen, Rbtree-Wurzeln, Ausrichtung und Metrikarrays |
| Mindestzone | Acht native Speicherseiten |

Für das gemessene LP64-Layout (`I=184`, `H=20576`, Pfaddatensatz 104 Bytes, Statistikdatensatz 144 Bytes), mit 64-Byte-Cache-Line, 4-KiB-Seiten und einem 20 Byte langen Cache-Pfad ergibt die Formel:

| Kapazität | Zone in Bytes | Zone in MiB |
|---:|---:|---:|
| 512 | 1654784 | 1.58 |
| 2048 | 5373952 | 5.12 |
| 8192 | 20242432 | 19.30 |

Der tatsächliche Aufgabenbedarf beträgt vor Slab-Rundung `I + index_bytes + 1 + pool_name_bytes`. Der eingebettete Index enthält ein Aktionsbyte plus Legacy-Schlüssel oder einen Namespace-Namen für den Generationsdurchlauf. Legacy-`purge_all` speichert nur das Aktionsbyte. Die Kapazität begrenzt wartende und aktive Zuteilungen zusammen. Native Größen, Cache-Line-Größe, `NGX_MAX_PROCESSES` und konfigurierte Pfade bestimmen den Bedarf; Windows- und 32-Bit-Layouts unterscheiden sich. Schutzdatensätze bei Reload verbrauchen weiteres SHM. Speicher kann vor Erreichen des Aufgabenlimits ausgehen.

Prozessspeicher wird separat benötigt. Jeder aktive Durchlauf verwendet einen festen Schlüsselpuffer, einen wiederverwendbaren Pfadpuffer und einen festen Frame je offenem Verzeichnis. Frames speichern Präfixlängen, ohne Vorfahrenpfade zu kopieren. Der Bedarf ist damit `O(depth + longest_path)`, unabhängig von der Dateianzahl. Verzeichnisstreams besitzen Plattformpuffer. Wartende Anfragen halten nur einen kleinen Timer-/Cleanup-Kontext ohne Durchlaufcursor. Thread-Stacks und Core-Pools benötigen weiteren Speicher.

Namespace-SHM hat eine separat konfigurierte Größe. Ein REFRESH-Scanner benötigt im gemessenen LP64-Layout einen festen Kandidatenpuffer/-kontext von 283864 Bytes (32 Einträge), Traversierungsrahmen und höchstens 32 Core-Subrequests im HTTP-Request-Pool. Der Seitenabschluss gibt den Request frei; die Fortsetzung beginnt einen neuen. Weitere Wartende reservieren kein Kandidatenarray.

<a id="throughput-and-latency"></a>

### Durchsatz und Latenz

Für einen ständig ausgelasteten Worker ist folgende Näherung hilfreich:

```text
B = tasks completed in a batch
T = throttle delay in milliseconds
D = elapsed batch processing time in milliseconds, including slice waits
rate_per_worker ~= 1000 * B / (D + T) tasks/s
```

Ohne `D` ergibt sich die reine Planungsobergrenze `1000 * B / T`: mit Standardwerten 1000 Aufträge/s je Worker. Das ist weder eine Dateilöschrate noch ein Messergebnis. Dauern zehn Aufträge insgesamt 200 ms, ergeben dieselben 10 ms Pause etwa 47,6 Aufträge/s. Worker teilen sich den Datenträger; eine Multiplikation mit ihrer Anzahl ist keine Durchsatzgarantie. Ein untätiger Worker benötigt bis zu `10 * T` zuzüglich Event-Loop-Verzögerung, bevor er neue Arbeit prüft.

Kleinere Gruppen oder längere Pausen reduzieren Arbeit zwischen Ruhephasen. Für geringere Worker-Latenz bei Datei-I/O den optionalen Pool verwenden. Kein Parameter begrenzt einen einzelnen Systemaufruf oder zerlegt einen Thread-Auftrag in Gruppen.

---

<a id="monitoring-and-debugging"></a>

## Monitoring und Debugging

Der [Status-Endpunkt](DIRECTIVES.de.md#cache_purge_queue_status) zeigt wartende und aktive Aufträge, Aufnahme-Wartezeit, Duplikate, Unlink-Ergebnisse und HIT/MISS. `202 Accepted` bestätigt Aufnahme oder Zusammenfassung, nicht die Löschung oder sofortige logische Invalidierung. Anfragelatenz gemeinsam mit Queue-Alter und Datenträgerkonkurrenz beobachten.

`cache_purge_traffic_class` wird im `http`-Kontext konfiguriert. Die Variable wird in der Log-Phase aktualisiert; nicht cachebare Upstream-Variablen wie `$upstream_http_*` werden daher nach Empfang der Antwort-Header ausgewertet. Die Aufschlüsselung steht unter `responses.by_class`; nicht zugeordnete Werte bleiben in den Gesamtzählern. Die SHM-Zone hält drei Klassenslots über Reloads hinweg. Ein Reload mit einem vierten neuen Namen wird abgelehnt; `nginx -t` prüft diese Grenze nicht. Siehe [cache_purge_traffic_class](DIRECTIVES.de.md#cache_purge_traffic_class).

| Stufe | Bedingung |
|---|---|
| `warn` | Zu langer Schlüssel, entfernter Auftrags-Pool oder begrenzter Konfigurationswert |
| `error` | Zugriff verweigert, Cache-Suche oder REFRESH-Profil fehlgeschlagen, Wiederholungen erschöpft; Core-Pool- oder Windows-Lesefehler |
| `crit` | Öffnen, Metadatenabfrage, Löschen oder Verzeichnisoperation fehlgeschlagen; POSIX-Core-Lesefehler |
| `alert` | Datei konnte nicht geschlossen werden; Master und Worker mit gleicher UID (`same-uid`); ein Epochen-Marker, der nicht dauerhaft gemacht werden kann; keine sichere Epoche (Cache abgeschaltet); ein Snapshot, der nicht in die Shared-Memory-Zone passt; Watchdog nicht verfügbar |
| `emerg` | Ungültige Konfiguration, inkompatibles SHM, Größenänderung oder Metadatenallokation bei Reload fehlgeschlagen; eine nicht wiederherstellbare Signalmaske, gefolgt von `exit(2)`. Namensraum-Persistenz: ein Dirty-Marker, der nicht angelegt, gesichert oder ersetzt werden kann, oder ein Epochen-Marker, der nicht angelegt werden kann; ein Rollback-Schritt, der beim Rückgängigmachen eines abgebrochenen Starts fehlschlägt; zwei Namensräume, die dasselbe Zustandsverzeichnis auflösen oder dieselbe Lock-Inode verwenden; ein Reload, der keinen verwendbaren gemeinsamen Zustand oder eine geänderte Namensraum-Identität vorfindet |
| `debug` | Zusätzlicher Anfrage- und Durchlaufkontext |

Diagnosen der Namensraum-Persistenz (alle mit dem Präfix `ngx_cache_purge: `; Meldungen auf Namensraum-Ebene nennen zusätzlich den Namensraum):

| Meldungsthema | Stufe | Bedeutung |
|---|---|---|
| `master and worker processes run as the same user` | `alert` | Lauf nicht persistent, solange der Lineage-Datensatz widerrufen werden kann, `same-uid`; sonst folgt der `no safe cache epoch`-Alert und der Cache wird mit derselben Ursache abgeschaltet |
| `cannot create state directory`, `cannot open state path`, `must be owned by the user running the nginx master`, `cannot restrict the state directory` | `warn` | Lauf nicht persistent, `state-directory`; Eigentümer und Modus korrigieren und neu starten |
| `no fork-safe open-file-description lock backend`, `cannot open namespace lock`, `namespace lock file is not a regular file` | `warn` | Lauf nicht persistent, `state-lock` |
| `is locked by another live nginx master` | `warn` | Cache abgeschaltet, `lock-contention`; ein zweiter Master wird nicht unterstützt |
| `the parent directory of the state path must be owned by the user running the nginx master` | `warn` | Cache abgeschaltet, `parent-directory` |
| `cannot precommit a running restore lease` | `alert` | Cache abgeschaltet, `control-directory` |
| `cannot create a running marker`, `cannot sync the running marker`, `cannot replace` | `emerg` | Der Dirty-Marker konnte nicht angelegt oder nicht dauerhaft gemacht werden; der Cache des Namensraums ist abgeschaltet (`state-directory`), und der `no safe cache epoch`-Alert folgt |
| `cannot create a new epoch` | `emerg` | Ein Epochen-Marker konnte nicht angelegt werden (E/A-Fehler); der Lauf ist degradiert (`state-directory`) oder, wenn der Lineage-Datensatz nicht widerrufen werden kann, abgeschaltet |
| `no safe cache epoch can be established` | `alert` | Cache abgeschaltet: `no-entropy`, wenn der CSPRNG des Betriebssystems nicht verfügbar ist, sonst ist der persistierte Zustand unbrauchbar (ein Marker, der nicht dauerhaft gemacht werden konnte, ein nicht vertrauenswürdiges übergeordnetes Verzeichnis oder Kontrollverzeichnis oder ein degradiertes Ergebnis, dessen Lineage-Datensatz nicht widerrufen werden konnte); nach Behebung der Ursache neu starten |
| `resolve to the same state directory`, `use the same lock inode` | `emerg` | Zwei Namensräume verweisen auf dasselbe Verzeichnis oder dieselbe Lock-Inode; der gesamte Start wird mit Rollback abgebrochen |
| `has no shared state`, `has no initialized shared state`, `has no active master persistence registry`, `changes state path`, `has shared state version`, `cache purge namespace zone identity changed` | `emerg` | Ein Reload fand keinen verwendbaren gemeinsamen Zustand oder eine geänderte Namensraum-Identität; ein vollständiger Neustart ist erforderlich |
| `cannot restore state directory mode during rollback`, `cannot remove new state directory` | `emerg` | Ein Rollback-Schritt ist beim Rückgängigmachen eines abgebrochenen Starts fehlgeschlagen; prüfen Sie das Zustandsverzeichnis, bevor Sie neu starten |
| `refusing to restore the persisted state` | `warn` | Kaltstart mit neuer Epoche; die Meldung nennt das Lease, den Lineage-Datensatz oder den Formatvertrag, der fehlgeschlagen ist, und das Zurücksetzen durch den Operator |
| `was not shut down cleanly; rotating its epoch` | `warn` | Dirty-Marker gefunden; Kaltstart |
| `running non-persistent for this run` | `warn` | Degradierter Modus mit der Ursache; die Invalidierung funktioniert im Arbeitsspeicher weiter, aber für den Namensraum wird kein früher und kein endgültiger Snapshot mehr geschrieben und der nächste Start ist kalt |
| `is draining for a shutdown snapshot; the invalidation is rejected`, `nginx is shutting down; the purge request is rejected` | `warn` | Ein spätes PURGE/REFRESH während des Herunterfahrens wurde abgelehnt |
| `refusing to publish a clean snapshot because a generation mutation is unfinished` | `error` | Der Dirty-Marker bleibt; der nächste Start rotiert |
| `the early shutdown snapshot attempt budget is exhausted` | `warn` | Der endgültige Snapshot versucht es einmal erneut |
| `cannot restore the master signal mask ... exits now` | `emerg` | Der Prozess wird mit Status 2 beendet; beheben Sie die Umgebung, die `pthread_sigmask` fehlschlagen ließ |
| `runs with its cache disabled; the purge request is refused` | `warn` | PURGE/REFRESH beantwortet mit `500 cache_unavailable` |

Moduldiagnosen verwenden die nativen NGINX-Logging-Funktionen und beginnen mit `ngx_cache_purge: `. NGINX ergänzt Schweregrad, Zeitstempel, Prozess-/Thread-IDs, errno-Text und Anfrage- oder Konfigurationskontext für die konfigurierte Ausgabe. Dateisystemmeldungen nennen die tatsächlich fehlgeschlagene Operation und den Pfad in Anführungszeichen; Namespace- und REFRESH-Fehler nennen das betroffene Objekt und den Ablehnungsgrund. Für die Erfassung einen standardmäßigen NGINX-Error-Log-Parser verwenden und nach dem Meldungspräfix filtern.

Debug-Meldungen verwenden `NGX_LOG_DEBUG_HTTP` und benötigen sowohl einen Build mit `--with-debug` als auch `error_log /var/log/nginx/error.log debug;`.

Warteschlangendruck erscheint in den Aufnahmemetriken, nicht als Warnung bei jedem Versuch. Bereits verschwundene Dateien sind ein erwarteter Wettlauf und erzeugen keine Moduldiagnose. Meldungen der NGINX-Core-Funktionen, darunter Konfigurationsparser, Speicherverwaltung, I/O und Thread-Pools, behalten das Core-Format; zur Fehlersuche das vollständige Protokoll prüfen.

```bash
tail -f /var/log/nginx/error.log | grep 'ngx_cache_purge:'
```

Geprüfte Diagnosen stehen unter [Logging-Prüfungen](../../t/TESTING.md#logging-contracts).

---

<a id="troubleshooting"></a>

## Fehlerbehebung

| Symptom | Prüfung oder Anpassung |
|---|---|
| Hohe Worker-Latenz bei großen Durchläufen | Hintergrundqueue und optionalen I/O-Pool aktivieren. Exakte/Vary-Operationen sowie Operationen ohne Hintergrundqueue bleiben synchron. |
| Mehr Aufnahme-Warteanfragen | Ankunftsrate, Queue-Alter, Pool-Kapazität und Plattenlast prüfen. Mehr Kapazität puffert Spitzen; Größenänderung erfordert Neustart. |
| Hohes iowait | `cache_purge_batch_size` reduzieren, `cache_purge_throttle_ms` erhöhen und Purge-Zufluss begrenzen. |
| Langsame Abarbeitung | Auftragsdauer und Datenträgerkonkurrenz messen, bevor Gruppen vergrößert oder Pausen verkürzt werden. |
| Client erwartet die bisherigen `412`/`404` | `cache_purge_legacy_status` entfernen; `200` mit `Cache-Purge-Code: no_match` auswerten. |
| Vary-Varianten bleiben bestehen | `cache_purge_vary_aware` aktivieren; Primär-Purge und 511-Byte-Grenze prüfen. |
| Angenommene Arbeit erscheint unvollständig | Aktive Aufträge, Wiederherstellung und Dateifehler prüfen. `202` ist kein Abschlussbeleg; vermutete SHM-Beschädigung erfordert Neustart. |
| Status zeigt `persistence: "degraded"`, `degraded_reason: "same-uid"` | Master und seine Worker teilen eine UID. Lassen Sie die Worker als anderen Benutzer laufen (`user ...;` unter einem root-Master) und starten Sie neu; ein Reload bewertet nicht neu. Bis dahin funktioniert die Invalidierung im Arbeitsspeicher und jeder Neustart ist kalt. Dieser degradierte Modus existiert nur, solange das übergeordnete Verzeichnis des Zustandsverzeichnisses master-privat ist; mit derselben Ursache und `persistence: "disabled"` konnte der Lineage-Datensatz nicht widerrufen werden und der Cache ist stattdessen aus. |
| `degraded_reason: "state-directory"` | Prüfen Sie, dass das Zustandsverzeichnis existiert, ein Verzeichnis ist, dem Master-Benutzer gehört und weder für Gruppe noch andere schreibbar ist (`chown`, `chmod 0700`), und starten Sie dann neu. |
| `degraded_reason: "state-lock"` | Die Plattform hat kein OFD-Lock-Backend, oder `.lock` ist keine reguläre, dem Master gehörende Datei mit genau einem Link und Modus `0600`. Persistenz benötigt Linux. |
| `degraded_reason: "watchdog"` | Der Shutdown-Watchdog konnte nicht angelegt oder neu gestartet werden, der Namensraum wurde daher für diesen Lauf degradiert. Für ihn wird kein früher und kein endgültiger Snapshot mehr geschrieben: Der Lineage-Datensatz ist vergiftet, der nächste Start ist kalt, und die Invalidierung funktioniert im Arbeitsspeicher weiter. Prüfen Sie den vorangehenden `alert` auf `pthread_create`-, `pthread_atfork`- oder Signalmaskenfehler. |
| `persistence: "disabled"`, jede Anfrage ist am Origin ein MISS | Lesen Sie `degraded_reason`: `no-entropy` (Zufälligkeit des Betriebssystems), `lock-contention` (ein zweiter lebender Master), `parent-directory` (übergeordnetes Verzeichnis des Zustandsverzeichnisses korrigieren), `control-directory` (`/var/lib/ngx-cache-purge` und sein übergeordnetes Verzeichnis korrigieren), `state-directory` (ein Marker konnte nicht dauerhaft gemacht werden) oder `same-uid` und `watchdog`: Der Lauf sollte degradiert werden, der Lineage-Datensatz konnte aber nicht widerrufen werden, weil das übergeordnete Verzeichnis des Zustandsverzeichnisses nicht master-privat ist oder der Datensatz nicht geschrieben werden konnte, daher wurde der Cache stattdessen abgeschaltet. Beheben Sie die Ursache und dieses übergeordnete Verzeichnis und starten Sie neu; nichts schaltet das Caching zur Laufzeit wieder ein. |
| Alles ist nach einem Neustart ein MISS | Nach einem Kaltstart zu erwarten: Ein unsauberer Shutdown, ein fehlgeschlagener oder nicht vertrauenswürdiger Snapshot oder ein vorheriger degradierter Lauf rotiert die Epoche. Prüfen Sie das Protokoll auf `was not shut down cleanly` oder `refusing to restore` und die Statusantwort auf einen degradierten Modus. |
| `committed_serial` hinter `serial` oder `mutation_in_progress: true` in der Statusantwort | In einem aktiven Namensraum (ohne `persistence`-Feld) ist eine Mutation in Arbeit; die drei Felder verschwinden, sobald sie committet. Bleiben sie, ist ein Worker zwischen den Mutationsschritten gestorben: Jeder Snapshot verweigert die saubere Veröffentlichung und der nächste Start rotiert die Epoche. Ein `degraded`- oder `disabled`-Eintrag führt die drei Felder immer mit, selbst an diesen gesunden Werten: Ihr bloßes Vorhandensein bedeutet dort nichts, nur `committed_serial` unter `serial` oder `mutation_in_progress: true` bedeutet etwas. |
| Der endgültige Shutdown protokolliert `refusing to publish a clean snapshot because a generation mutation is unfinished` | Der Dirty-Marker bleibt und der nächste Start rotiert die Epoche; außer der Origin-Last eines Kaltstarts ist nichts zu tun. `poisoned` wird nur durch diesen endgültigen Snapshot verriegelt, während die Worker bereits weg sind, daher kann eine Statusantwort normalerweise kein `poisoned: true` zeigen; suchen Sie nicht dort danach. |
| PURGE oder REFRESH bekommt während eines Herunterfahrens keine Antwort | Erwartet: Sobald der frühe Snapshot begonnen hat, werden Invalidierungen abgelehnt und protokolliert. Nach dem Neustart erneut versuchen. |
| PURGE oder REFRESH liefert `500 cache_unavailable` | Der Cache des Namensraums ist abgeschaltet; siehe die Zeile `persistence: "disabled"`. |

---

<a id="temporary-directories"></a>

## Temporäre Verzeichnisse

Durchläufe überspringen konfigurierte temporäre Unterverzeichnisse der Cache-Wurzel anhand vollständiger Pfadkomponenten. Namen wie `proxy_temp` sind nicht reserviert, wenn sie nicht als temporärer Pfad konfiguriert sind. Nur reguläre Dateien mit genau 32 hexadezimalen Zeichen im Dateinamen sind Löschkandidaten. Numerische und mit Suffix versehene temporäre Cache-Schreibdateien werden übersprungen, auch bei `use_temp_path=off`.

Jeder Durchlauf prüft außerdem native Header-Version, Offsets, vollständigen `KEY: `-Marker, CRC32 und Schlüssel-/Varianten-Dateihash bei maximal 8192 Schlüsselbytes. Ungültige, verkürzte, fremde oder nicht passende Dateien werden auch bei purge-all übersprungen. ETag-/Vary-Längen genau am Core-Maximum sind erlaubt. Formatprüfung authentifiziert keine bösartige Datei.

Der konfigurierte Cache-Root darf ein Symlink oder eine Windows-Junction sein. Untergeordnete Symlinks/Reparse Points werden übersprungen. Auf POSIX mit vollständigem Feature-Probe nutzen Kindverzeichnisse und Dateien Core-`ngx_openat_file`/`ngx_file_at_info` mit No-follow-Flags; gelöscht wird relativ zum gehaltenen Elternverzeichnis. Das verhindert Umleitung durch ausgetauschte untergeordnete Symlinks, ist aber keine Sandbox gegen das Verschieben bereits offener Verzeichnisse. Windows und ältere Unix-Systeme verwenden Core-Vollpfadoperationen mit Linkprüfung und behalten ein Pfadaustauschrennen. Auch Legacy-Exact-Lookup/-Löschung verwendet Vollpfade. Cache-Wurzeln privat halten; keine nicht vertrauenswürdigen Schreiber zulassen.

Konfigurierte Pfade einheitlich und kanonisch schreiben. Vergleiche lösen keine Symlink-, Mount- oder Unicode-Aliase auf. Wartende Aufträge behalten ihren Schutzsatz; neuere Duplikate aktualisieren wartende Arbeit oder die nächste Wiederholung. Ein laufender Durchlauf behält seinen bisherigen Satz. Es handelt sich nicht um die Vereinigung aller lebenden Worker-Generationen. Betroffene Pfade während wartender oder aktiver Aufträge nicht umwidmen.

---

<a id="testing"></a>

## Tests

Die [Testübersicht](../TEST_COVERAGE.md) (Englisch) zeigt geprüfte Fälle und verbleibende Lücken.

Gesamte Suite in Docker bauen und ausführen:

```sh
make test-all
NGINX_VERSION=1.31.10 make test-all
```

Unter `t/` bleiben die vorhandenen Compose-Dienste verfügbar:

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

Mit dem Compose-Plugin `docker compose` statt `docker-compose` verwenden. Die Makefiles erkennen beide Befehle. `nginx-test` und `make test-all` führen alle sieben `t/*.t`-Suiten über denselben `prove`-Einstieg wie CI aus. Das Integrationsimage enthält native Hilfs-/Layoutprüfungen und Laufzeittests für die Pool-Ausführung. Strikte Builds ohne Threads prüfen die inkrementelle Ausführung. Jeder fehlgeschlagene Test lässt den Befehl fehlschlagen.

Strenge Builds, Sanitizer, Valgrind, Plattformjobs und Berichte beschreibt [`t/TESTING.md`](../../t/TESTING.md). Alle GitHub-Jobs stehen in `build-test-release.yml`.

<a id="security"></a>

## Sicherheit

- PURGE-Endpunkte mit `allow`- / `deny`-Direktiven oder einer Authentifizierung auf dem Upstream beschränken. Niemals öffentlich zugänglich machen.
- `cache_purge_queue_size` passend zum Datenverkehr festlegen, um den Shared-Memory-Verbrauch bei Anfragestürmen zu begrenzen.
- Purge-Locations gegebenenfalls mit `limit_req` kombinieren, um PURGE-Anfragen unabhängig vom normalen Datenverkehr zu begrenzen.
- Generationsmodus: Das Zustandsverzeichnis muss dem Benutzer gehören, unter dem der nginx-Master läuft, und darf weder für dessen Gruppe noch für andere beschreibbar sein, und Persistenz erfordert unter Linux verschiedene Master- und Worker-Benutzer. Ein Verstoß, eine Same-UID-Bereitstellung, ein zweiter lebender Master oder ein fehlender OS-CSPRNG degradiert oder schaltet den Namensraum mit einem sichtbaren Status und Protokoll ab, statt nginx zu stoppen; siehe das [Vertrauensmodell](#trust-model) und die [Ursachentabelle](DIRECTIVES.de.md#namespace-degraded-and-disabled-modes). Halten Sie den Kontrollpfad, den Zustandspfad und jeden Vorfahren während der Lebensdauer des Caches nicht durch einen Angreifer beschreibbar, und [setzen Sie den Zustand](MIGRATION.de.md#resetting-and-recovering-namespace-state) nach jeder Verletzung zurück: Das Modul lehnt aktuell nicht vertrauenswürdige Pfade ab, kann aber keinen historischen Rollback erkennen.
- Generationsmodus: Jeder unterschiedliche PURGE-Selektor kann Regeln hinzufügen, und ein Selektor darf bis zu 8096 Bytes lang sein. Wird `cache_purge_namespace` ausgeschöpft, wird der Namespace zurückgesetzt, alle seine Einträge werden invalidiert und `507` zurückgegeben. Beschränken Sie, wer PURGE und REFRESH senden darf, und alarmieren Sie bei einem steigenden `full`-Zähler in der Statusantwort.

