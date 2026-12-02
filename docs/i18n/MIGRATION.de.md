# ngx_cache_purge

[README](README.de.md) · [Direktiven](DIRECTIVES.de.md)

<a id="migration"></a>

## Migration

<a id="queue-and-status-changes"></a>

### Änderungen an Queue und Status

Änderungen am SHM-Layout erfordern einen vollständigen Neustart. Methoden-/ACL-Syntax und Protokollhandler bleiben erhalten. v4 verwendet standardmäßig JSON, übereinstimmende Ergebniskennungen in Header und Antwortkörper sowie `200 no_match` bei fehlendem Eintrag. `cache_purge_legacy_status` erzeugt nur eine Warnung. Passen Sie Clients an den [HTTP-Vertrag](../HTTP_RESPONSES.md) an. Die Kapazität umfasst zugewiesene Aufgaben; Überlast wartet auf Zulassung. Aktive Duplikate können einen weiteren Durchlauf vormerken.

Status ergänzt Felder und erhält vorhandene Feldnamen. `requests.overflow` zählt nun Aufnahme-Warteanfragen. Metriken sind Näherungen mit kumulativen 64-Bit-Zählern. Ein Thread-Build registriert `default` automatisch bei Verwendung; für isoliertes Purge-I/O einen benannten Pool wählen. Auch reine Statuskonfigurationen allokieren SHM.

Generationsinvalidierung und REFRESH werden in v4.0 explizit aktiviert. `cache_purge_key` binden und `$cache_purge_key` in jeder beteiligten Location als vollständigen nativen Cache-Schlüssel verwenden. Dies ändert Dateinamen; vorhandene Legacy-Dateien sind kalt und bleiben bis zur Core-Ablaufbereinigung oder expliziten Legacy-Löschung. Zustandsmarker beim Cache aufbewahren. Bestehende PURGE-Locations erhalten kein REFRESH. Nutzer des experimentellen PR60 müssen neuen Endpunkt, Profil und Seitennavigation konfigurieren; dessen unbegrenzte Antwort, erratene URI-/Host-Zuordnung und implizite Methodenerweiterung sind keine Kompatibilitätsgarantien.

<a id="enabling-namespace-persistence"></a>

### Namensraum-Persistenz aktivieren

Generationsschlüssel sind ein Opt-in (siehe oben). Die Epoche und die Regeln eines Namensraums über geordnete Neustarts hinweg zu erhalten, ist ein weiteres Opt-in mit Voraussetzungen. Der Vertrag steht unter [Generation-Schlüsselbetrieb](OPERATIONS.de.md#the-clean-restart-contract); die Referenz in den [Direktiven](DIRECTIVES.de.md#cache_purge_namespace).

1. Lassen Sie den Master und seine Worker als verschiedene Benutzer laufen. Ein root-Master mit `user nobody;` (oder jedem anderen Worker-Benutzer) genügt. Ein nicht-root-Master, `user root` und rootless nginx genügen nicht: Ein solcher Lauf stellt nie etwas wieder her und veröffentlicht keinen Snapshot, und es gibt kein Opt-in. Er läuft nur dann nicht persistent (`degraded_reason: same-uid`), solange der Lineage-Datensatz widerrufen werden kann, d. h. solange das übergeordnete Verzeichnis des Zustandsverzeichnisses dem Master gehört und weder für Gruppe noch andere schreibbar ist; sonst ist sein Cache abgeschaltet und Anfragen werden mit derselben Ursache durchgereicht. Nur Linux stellt die benötigten Sperr- und Deskriptor-Backends bereit.
2. Bereiten Sie das übergeordnete Verzeichnis des Zustandsverzeichnisses vor. Es muss dem Master-Benutzer gehören und weder für Gruppe noch andere schreibbar sein, weil der Lineage-Datensatz neben dem Verzeichnis geschrieben wird. Für einen root-Master und das Zustandsverzeichnis `/var/lib/nginx/cache-purge`:
   ```sh
   install -d -o root -g root -m 0755 /var/lib/nginx
   ```
   Das Zustandsverzeichnis legt der Master bei Fehlen selbst mit Modus `0700` an. Hat eine ältere Version es dem Worker-Benutzer gehörend hinterlassen, einmal zurückgeben: `chown root /var/lib/nginx/cache-purge && chmod 0700 /var/lib/nginx/cache-purge`. Ein eingehängter Datenträger muss dem Master dieselbe Eigentümerschaft zeigen.
3. Bereiten Sie den Ort des Kontrollverzeichnisses vor. Das Modul legt `/var/lib/ngx-cache-purge` bei der ersten Nutzung mit Modus `0700` an; sein übergeordnetes Verzeichnis (`/var/lib`) muss dem Master-Benutzer gehören und weder für Gruppe noch andere schreibbar sein, und der Ort muss für den Master schreibbar sein. Stellen Sie in einem Container sicher, dass es kein schreibgeschützter oder dem Worker gehörender Mount ist. Kann dort kein Lease veröffentlicht werden, ist der Namensraum-Cache abgeschaltet (`control-directory`).
4. Halten Sie das Verzeichnis lokal. Netzwerkdateisysteme sowie ein zwischen Hosts oder zwischen verschiedenen Modulversionen geteiltes Zustandsverzeichnis liegen außerhalb der Vertrauensgarantie.
5. Deklarieren Sie den Namensraum, binden Sie ihn mit `cache_purge_key`, verwenden Sie `$cache_purge_key` als nativen Cache-Schlüssel und starten Sie nginx. Prüfen Sie Protokoll und Statusantwort: Ein gesunder Namensraum zeigt kein `persistence`-Feld. Der erste Start ist per Definition ein Kaltstart, weil noch kein Snapshot existiert.
6. Stoppen Sie nginx geordnet, damit der erste Snapshot committet wird, und starten Sie erneut: Die Statusantwort behält dieselbe `epoch`, und unberührte Einträge sind wieder HIT. Ein unsauberer Shutdown, ein Kill vor Abschluss des Snapshots oder ein degradierter Lauf rotiert die Epoche beim nächsten Start, und jeder Eintrag ist wieder ein MISS.

Ein Reload bewertet die Umgebung nie neu: Eine Änderung des Worker-Benutzers oder die Korrektur eines Verzeichnisses wirkt erst nach einem vollständigen Neustart. Eine Änderung von Größe, Pfad oder Name des Namensraums erfordert ohnehin einen vollständigen Neustart.

Verhalten, das mit dem Persistenz-Build einhergeht: PURGE und REFRESH antworten `500 cache_unavailable`, solange ein Namensraum-Cache abgeschaltet ist; Invalidierungen, die eintreffen, nachdem ein Shutdown-Snapshot begonnen hat, werden abgelehnt, der Client erhält keine Erfolgsmeldung, und das Protokoll nennt die Ablehnung; und `namespaces[].epoch` bleibt in der Statusantwort über einen sauberen, vertrauenswürdigen Neustart hinweg erhalten, statt sich bei jedem vollständigen Neustart zu ändern. Siehe [HTTP-Antworten](../HTTP_RESPONSES.md).

<a id="resetting-and-recovering-namespace-state"></a>

### Namensraum-Zustand zurücksetzen und wiederherstellen

Das Modul löscht nie einen Snapshot oder einen Lineage-Datensatz und kann einen vollständigen Rollback außerhalb der angenommenen Grenze nicht erkennen. Ein Reset ist daher eine Operatoraktion mit definierter Grenze:

| Aktion | Wirkung |
|---|---|
| Nur die Zustandsdateien löschen (`<hex(name)>.state`, Marker, Epochen-Dateien) oder nur den Lease-Datensatz | Der alte Snapshot wird nie wiederhergestellt: Der nächste Start ist kalt, schreibt einen frischen Snapshot und ein frisches Lease, und warme Neustarts setzen nach dem eigenen sauberen Commit wieder ein |
| Die Zustandsdateien und den Lease-Datensatz löschen oder einen wirklich frischen Zustandspfad konfigurieren | Alles ist sofort zurückgesetzt: Der nächste Start ist ein stiller Kaltstart |
| Nur Berechtigungen reparieren | Keine Wiederherstellung. Die automatische Wiederherstellung vertraut einem reparierten Pfad wieder; nach jedem Verstoß eine der Zeilen darüber verwenden |

Verwenden Sie den Reset, wenn das Zustandsverzeichnis, sein übergeordnetes Verzeichnis, das Kontrollverzeichnis oder ein Vorfahre zu irgendeinem Zeitpunkt für einen Angreifer oder den Worker-Benutzer schreibbar war; wenn ein Worker kompromittiert wurde, auch wenn kein Angreifer je das Zustandsverzeichnis beschrieben hat, weil die Regeln im gemeinsamen Speicher liegen und der nächste saubere Shutdown alles dort von einem bösartigen Worker Geänderte persistent macht; wenn ein Snapshot oder Lineage-Datensatz außerhalb des Moduls ersetzt wurde; nach einem degradierten Lauf, wenn kein alter Zustand bleiben darf; bevor Sie nach einer Version ohne Persistenz wieder auf eine Version mit Persistenz upgraden (siehe [Zurückrollen](#rolling-back)); oder wenn das Protokoll eine abgelehnte Wiederherstellung nennt und ein sauberer Zustand dem Warten auf den nächsten sauberen Commit vorgezogen wird.

Ein abgelehnter oder degradierter Start ist nie ein Grund, das NGINX-Cache-Verzeichnis zu leeren: Cache-Dateien tragen die Epoche im Schlüssel, eine rotierte Epoche macht sie also von selbst unerreichbar, und sie laufen über den normalen Cache-Manager ab.

<a id="binary-upgrade"></a>

### Binär-Upgrade

Ein Master, der startet, während der vorherige noch lebt, findet das Zustandsschloss gehalten und schaltet den Cache jedes persistenten Namensraums für seine gesamte Lebensdauer mit der Ursache `lock-contention` ab: Anfragen werden an den Ursprung durchgereicht, und PURGE und REFRESH antworten mit `500 cache_unavailable`. Zur Laufzeit schaltet nichts den Cache wieder ein; weder ein Reload noch der Exit des alten Masters ändert daran etwas. Führen Sie nach einem Binär-Upgrade (`USR2`) einen vollständigen Neustart von nginx aus, um den Cache zurückzubekommen. Ein Master, der erst startet, nachdem der vorherige beendet wurde, stellt normal wieder her; genau das leistet ein geordnetes Stoppen und anschließendes Starten.

<a id="rolling-back"></a>

### Zurückrollen

Eine Version ohne Namensraum-Persistenz lässt das Zustandsverzeichnis unberührt. Läuft eine solche Version auf einem Cache, den die Version mit Persistenz persistiert hat, und Sie upgraden später wieder, wird der letzte saubere Snapshot so wiederhergestellt, wie er war. Seine Epoche macht jede Cache-Datei von vor dem Zurückrollen wieder erreichbar, auch Objekte, auf die während der Laufzeit der anderen Version ein PURGE ausgeführt wurde, weil diese Version diese PURGEs nicht festhalten konnte. Setzen Sie den Zustand vor dem Upgrade zurück: Löschen Sie die Zustandsdateien und den Lease-Datensatz, oder konfigurieren Sie einen wirklich frischen Zustandspfad. Der nächste Start ist dann ein Kaltstart mit neuer Epoche.

<a id="from-the-original-frickle-module"></a>

### Vom ursprünglichen FRiCKLE-Modul

Methoden-/Zugriffslisten- und Zone/Schlüssel-Formen bleiben verfügbar. Fehlende Einträge liefern `200 no_match`; entfernen Sie `cache_purge_legacy_status` und aktualisieren Sie Clients. Hintergrundverarbeitung aktivieren Sie mit:

```nginx
http {
    cache_purge_background_queue on;
}
```

<a id="from-nginx-selective-cache-purge-module"></a>

### Von nginx-selective-cache-purge-module

Das Modul ersetzen. Die Hintergrundqueue ist jetzt integriert. Bisherige Queue-Parameter auf `cache_purge_queue_size`, `cache_purge_batch_size` und `cache_purge_throttle_ms` abbilden.
