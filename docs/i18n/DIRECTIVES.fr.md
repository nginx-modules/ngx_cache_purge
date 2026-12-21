[ngx_cache_purge](README.fr.md)

<a id="directives"></a>

# Directives

<a id="proxy_cache_purge"></a>

## `proxy_cache_purge`

```
Syntax:  proxy_cache_purge on | off;
         proxy_cache_purge <method> [purge_all] from all | <cidr> ...;
         proxy_cache_purge <zone> "<key_expression>";
Default: off
Context: http, server, location
```

**Forme intégrée** (`from …`) — intercepte la méthode indiquée dans le location proxy et purge l’entrée. `on` abrège `PURGE`, `off` désactive. Restreignez par CIDR ou autorisez tous avec `from all`. `purge_all` avant `from` vide toute la zone indépendamment de l’URI.

**Location séparé** (zone et clé) — autorisé seulement dans un location de purge, généralement une regex capturant la clé. Recherche la zone par nom et purge l’expression compilée. Incompatible avec `proxy_cache` et `proxy_pass` dans ce même location.

<a id="fastcgi_cache_purge"></a>

## `fastcgi_cache_purge`

```
Syntax:  fastcgi_cache_purge on | off;
         fastcgi_cache_purge <method> [purge_all] from all | <cidr> ...;
         fastcgi_cache_purge <zone> "<key_expression>";
Default: off
Context: http, server, location
```

Équivalent à `proxy_cache_purge` pour les zones FastCGI définies par `fastcgi_cache` / `fastcgi_cache_path`.

<a id="scgi_cache_purge"></a>

## `scgi_cache_purge`

```
Syntax:  scgi_cache_purge on | off;
         scgi_cache_purge <method> [purge_all] from all | <cidr> ...;
         scgi_cache_purge <zone> "<key_expression>";
Default: off
Context: http, server, location
```

Équivalent à `proxy_cache_purge` pour les zones SCGI définies par `scgi_cache` / `scgi_cache_path`.

<a id="uwsgi_cache_purge"></a>

## `uwsgi_cache_purge`

```
Syntax:  uwsgi_cache_purge on | off;
         uwsgi_cache_purge <method> [purge_all] from all | <cidr> ...;
         uwsgi_cache_purge <zone> "<key_expression>";
Default: off
Context: http, server, location
```

Équivalent à `proxy_cache_purge` pour les zones uWSGI définies par `uwsgi_cache` / `uwsgi_cache_path`.

<a id="cache_purge_response_type"></a>

## `cache_purge_response_type`

```
Syntax:  cache_purge_response_type json | html | xml | text | none;
Default: json
Context: http, server, location
```

Choisit le format des réponses PURGE réussies ; JSON est utilisé par défaut. `Cache-Purge-Code` correspond au code du corps. Les réponses du module incluent `Cache-Control: no-store` ; les erreurs utilisent `application/problem+json` selon la RFC 9457. Les clés textuelles sont échappées ; les clés binaires sont encodées en Base64 avec indication de l’encodage.

`none` supprime le corps PURGE : une opération réussie et terminée renvoie `204`, un travail accepté en arrière-plan conserve `202` et les erreurs conservent 4xx/5xx. État et REFRESH gardent leur JSON structuré. Voir le [contrat HTTP](../HTTP_RESPONSES.md) pour les codes, champs et limites.

<a id="cache_purge_background_queue"></a>

## `cache_purge_background_queue`

```
Syntax:  cache_purge_background_queue on | off;
Default: off
Context: http
```

Active le traitement différé des jokers et de `purge_all`. Renvoie `202 Accepted` après mise en file ou regroupement avec une tâche identique en attente/active. Les purges exactes ne changent pas.

Cette option contrôle les purges historiques par joker/totales. Une liaison `cache_purge_key` utilise toujours nettoyage différé et réponse logique `200`, même option désactivée.

File pleine ou allocation échouée maintient la requête ouverte jusqu’à admission, sans parcours pendant l’attente. Un doublon peut être admis à capacité maximale. Échouer à allouer le petit état d’attente renvoie `500`. Le nettoyage de déconnexion annule le temporisateur et libère la jauge d’attente.

Pour cet indicateur et `cache_purge_vary_aware`, la dernière valeur déclarée prévaut. Les valeurs invalides sont rejetées. `cache_purge_legacy_status` est obsolète et ignoré. Threads et cycle de vie : [modèle d’exécution](../ARCHITECTURE.md#execution-model).

<a id="cache_purge_queue_size"></a>

## `cache_purge_queue_size`

```
Syntax:  cache_purge_queue_size <number>;
Default: 1024
Minimum: 1
Context: http
```

Maximum de tâches inachevées sur toutes les racines. Attentes et tâches attribuées consomment la capacité. Les doublons partagent une allocation ; une répétition conserve allocation et place. Les tâches distinctes attendent une place libre.

La zone partagée est créée avec le traitement de fond ou le statut. Changer la capacité exige un redémarrage même si la taille arrondie reste identique. Reload refuse le redimensionnement pour préserver le travail. Ajouter des racines peut aussi nécessiter mémoire et redémarrage. Drainez d’abord les tâches devant finir.

Déclarer un espace de noms crée également la file.

La zone inclut tâches, métadonnées de chemins et métriques alignées des workers. Elle dépend de la compilation et des chemins ; voir [dimensionnement mémoire](../OPERATIONS.md#memory-sizing).

<a id="cache_purge_thread_pool"></a>

## `cache_purge_thread_pool`

```
Syntax:  cache_purge_thread_pool <name>;
Default: default
Context: http, server, location
```

Sélectionne l’exécuteur des tâches de fond admises, avec héritage normal. Exemple :

```nginx
thread_pool purge_io threads=2 max_queue=128;
http {
    cache_purge_background_queue on;
    cache_purge_thread_pool purge_io;
}
```

NGINX valide les pools et signale la fin par l’événement natif de tâche ; aucune structure privée ni file de fin n’est copiée. Avec threads, les pools personnalisés doivent exister. Sans threads ou sous Windows, la directive est acceptée avec tranches bornées. Un pool plein retarde l’exécution sans ramener l’E/S dans la boucle. Les pools dédiés ajoutent piles et changements de contexte.

<a id="cache_purge_batch_size"></a>

## `cache_purge_batch_size`

```
Syntax:  cache_purge_batch_size <number>;
Default: 10
Minimum: 1
Maximum: 64
Context: http
```

Maximum de tâches par worker entre pauses. L’avancement survit aux tranches et aux fins de threads. Une file vide termine le lot. Les valeurs supérieures à 64 sont plafonnées avec avertissement ; zéro est rejeté.

Contrôle des tâches, pas des fichiers ni la durée des callbacks. Réduire ajoute des pauses sans interrompre le parcours actif d’un thread. Combinez avec `cache_purge_throttle_ms` pour régler la charge disque.

<a id="cache_purge_throttle_ms"></a>

## `cache_purge_throttle_ms`

```
Syntax:  cache_purge_throttle_ms <time>;
Default: 10ms
Minimum: 1ms
Context: http
```

Pause entre lots. Accepte `10ms`, `500ms`, `1s` et des composés entre guillemets comme `"2s 500ms"`. Un entier sans unité indique des millisecondes : `10` équivaut à `10ms`. Il produit un avertissement évité par une unité explicite.

Un worker inactif vérifie après dix fois cet intervalle. Tranches incomplètes et mutex occupé utilisent 1 ms. Ce sont des intervalles minimaux de planification, pas des échéances. Zéro et valeurs hors plage sûre de la plateforme sont refusés.

Admission, saturation du pool et reprises différées sont sondées toutes les 10 ms.

<a id="cache_purge_queue_status"></a>

## `cache_purge_queue_status`

```
Syntax:  cache_purge_queue_status <cache_path>;
Default: not configured
Context: location
```

Sert un instantané JSON GET/HEAD avec `Cache-Control: no-store`. Le chemin doit correspondre à une racine configurée ; sinon le chargement échoue, même sans traitement de fond. Restreignez l’accès :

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

`queue` décrit la file partagée de tous les chemins :

| Champ | Type / unité | Sens |
|---|---|---|
| `size` | Entier / tâches | Tâches attendant un worker |
| `running` | Entier / tâches | Tâches attribuées, y compris l’attente de pool |
| `max_size` | Entier / tâches | Capacité totale en attente et attribuée |
| `wait_time` | Entier / millisecondes | Âge de la plus ancienne attente ; zéro si vide |
| `full` | Booléen | L’échantillon en attente plus attribué atteint la capacité |

`cache` décrit la racine choisie par ce location :

| Champ | Type / unité | Sens |
|---|---|---|
| `pending.total` | Entier / tâches | Attentes de ce cache |
| `pending.full` | Entier / tâches | `purge_all` en attente, inclus dans `pending.total` |
| `active` | Entier / tâches | Attribuées jusqu’à fin de comptabilisation |
| `requests.overflow` | Entier / requêtes | Attentes d’admission, y compris blocage/allocation |
| `requests.deduplicated` | Entier / requêtes | Regroupées avec du travail en attente ou actif |
| `requests.waiting` | Entier / requêtes | Attentes d’admission actuelles pour ce cache |
| `files.deleted` | Entier / fichiers | Suppressions de fond réussies rapportées en fin de passage |
| `files.errors` | Entier / erreurs | Échecs de suppression hors fichier déjà absent |
| `files.bytes` | Entier / octets | Tailles logiques estimées des fichiers supprimés |
| `responses.hit`, `responses.miss` | Entier / requêtes principales | Décisions natives HIT/MISS observées en phase de log |
| `responses.hit_ratio` | Nombre / 0..1 | HIT / (HIT + MISS), ou zéro sans observation |
| `responses.by_class.<name>.hit`, `.miss` | Entier / requêtes principales | Décisions HIT/MISS des requêtes classées `<name>` ; sous-ensemble des totaux |
| `responses.by_class.<name>.hit_ratio` | Nombre / 0..1 | HIT / (HIT + MISS) de cette classe, ou zéro sans observation |
| `logical.invalidations` | Entier / décisions | Invalidations publiées, doublons et REFRESH compris |
| `cleanup.scan_errors` | Entier / erreurs | Échecs de métadonnées/ouverture/lecture/fermeture/allocation de fond |
| `cleanup.retries` | Entier / passages | Passages supplémentaires après échec du nettoyage |
| `cleanup.exhausted` | Entier / tâches | Tâches retirées après trois reprises échouées |

`namespaces` présente les entrées `cache_purge_namespace` configurées, quel que soit le cache choisi par cette location : tous les chemins de cache d’un espace de noms partagent son état de générations. Chaque entrée est copiée sous le verrou de son espace de noms. Les entrées sont relevées séparément ; la liste n’est pas un instantané global.

| Champ | Type / unité | Signification |
|---|---|---|
| `name` | Chaîne | Nom de l’espace de noms dans le préfixe de clé `p4:<name>:` |
| `epoch` | Chaîne / 10 chiffres | Époque de l’état courant de l’espace de noms ; conservée après un redémarrage propre et de confiance, rotation sinon |
| `baseline` | Chaîne / 16 chiffres hexadecimaux en minuscules | Génération des clés qu’aucune règle n’a augmentée ; une invalidation de tout l’espace la fixe à `serial` |
| `serial` | Chaîne / 16 chiffres hexadecimaux en minuscules | Numéro de séquence démarrant à 1, augmenté à chaque invalidation publiée dans cette époque |
| `committed_serial` | Chaîne / 16 chiffres hexadecimaux en minuscules | Dans un espace de noms actif, présent uniquement quand la preuve est « bruyante » ; dans une entrée dégradée ou désactivée, toujours présent (voir ci-dessous) : numéro de séquence de la dernière invalidation entièrement validée ; un instantané refuse de se publier propre tant que cette valeur est en retard sur `serial` ou qu’une mutation est en cours, si bien qu’une mutation interrompue ne se retrouve jamais derrière un bail propre |
| `mutation_in_progress` | Booléen | Dans un espace de noms actif, présent uniquement quand la preuve est « bruyante » ; dans une entrée dégradée ou désactivée, toujours présent (voir ci-dessous) : `true` pendant qu’une invalidation se trouve entre ses étapes de mutation durables ; l’espace de noms continue de servir, mais aucun instantané ne peut se publier propre avant que la mutation soit validée |
| `poisoned` | Booléen | Dans un espace de noms actif, présent uniquement quand la preuve est « bruyante » ; dans une entrée dégradée ou désactivée, toujours présent (voir ci-dessous) : `true` dès que l’instantané final d’arrêt a observé une mutation inachevée (un mutateur mort) : chaque instantané de cette exécution refuse de se publier propre et le démarrage suivant fait tourner l’époque au lieu de restaurer |
| `full` | Entier / événements | Échecs d’allocation de règles qui ont réinitialisé cet espace de noms ; non nul signifie que `cache_purge_namespace` était épuisé |
| `rules` | Booléen | `true` tant qu’une invalidation exacte ou par préfixe est active, jusqu’à la prochaine invalidation de tout l’espace (la pression de la mémoire partagée peut aussi élargir une invalidation à tout l’espace) |
| `persistence` | Chaîne | Présent uniquement quand l’exécution n’est pas entièrement persistante : `degraded` s’exécute sans persistance (époque en mémoire), `disabled` s’exécute avec le cache désactivé et transmet chaque requête à l’origine |
| `degraded_reason` | Chaîne | Présent avec `persistence` : `same-uid` (le master et les workers partagent le même UID ; sans persistance seulement tant que l’enregistrement de lignée peut être révoqué, sinon le cache est désactivé), `state-directory` (le répertoire d’état, un marqueur dirty ou un marqueur d’époque n’ont pas pu être créés, vérifiés ou prouvés durables), `state-lock` (pas de backend de verrou OFD, ou le fichier de verrou n’est pas un fichier ordinaire de confiance), `lock-contention` (un autre master vivant détient le verrou ; le cache est désactivé), `snapshot-io` (une allocation mémoire a échoué pendant l’analyse en mémoire d’un instantané qui avait passé les contrôles de bail et de lignée), `no-entropy` (le CSPRNG du système d’exploitation était indisponible ; le cache est désactivé), `watchdog` (le watchdog d’arrêt n’a pas pu être créé ou redémarré ; aucun instantané n’est écrit pendant cette exécution), `parent-directory` (le répertoire parent de l’enregistrement de lignée n’est pas privé au master ; le cache est désactivé), `control-directory` (un bail de restauration en cours n’a pas pu être publié dans le répertoire de contrôle ; le cache est désactivé). Voir [modes dégradé et désactivé](#namespace-degraded-and-disabled-modes) |

Les trois champs de preuve de mutation ne sont omis que par un espace de noms actif, lorsqu’ils ne feraient que répéter la valeur saine par défaut (un espace de noms entièrement validé) ; ils apparaissent dès que l’un vaut `true`, qu’une mutation est en cours ou que `committed_serial` est en retard sur `serial`. Chaque entrée `degraded` ou `disabled` porte les trois, avec `persistence` et `degraded_reason`, même à leurs valeurs saines ; leur simple présence ne signifie donc rien dans une telle entrée. `baseline` et `serial` ont la même largeur fixe que la génération d’une clé et se comparent comme des chaînes. `namespaces_complete` vaut `false` lorsque la liste est tronquée pour tenir dans la réponse. Les entrées renvoyées restent utilisables ; un espace de noms absent est inconnu. Voir [lire les fichiers de cache en mode générations](OPERATIONS.fr.md#reading-cache-files).

`pending.full` compte les purges complètes. Le joker de clé `*` est une autre opération. `active` comprend les attentes de pool ; exclu de `queue.size` et `pending.total`, il consomme néanmoins la capacité.

Pour un balayage regroupé, `pending.full` reflète la classification de la première tâche admise. Scans/sondes REFRESH ne comptent ni dans la profondeur de file ni dans les erreurs de suppression. Une reprise différée déplacée peut faire de `wait_time` l’âge de la tête échantillonnée plutôt que l’attente maximale.

Chaque slot de processus a un écrivain dans la boucle ; débuts et pas sont alignés sur les lignes de cache. Les threads retournent par événements de fin. Le lecteur ne prend ni mutex ni atomic fetch-add, même avec zéro. En 64 bits, lectures/écritures volatile alignées ordinaires ; en 32 bits, contrôles de séquence bornés protégeant les lectures 64 bits, avec omission possible d’un segment occupé. Les champs sont approximatifs, non transactionnels entre workers. L’admission utilise l’état de contrôle verrouillé, jamais les métriques.

Les cumuls saturent au maximum unsigned 64 bits, persistent au reload et repartent à zéro au redémarrage. La jauge d’attente suit le nettoyage des requêtes. Opérations synchrones et suppressions du cache manager sont exclues. Les octets estiment des longueurs, pas les blocs ni l’espace récupéré : lecteurs ouverts et écritures concurrentes influent. Les résultats partiels comptent ; ceux d’un worker planté peuvent manquer. Ce n’est pas un journal d’audit.

HIT/MISS compte uniquement les requêtes principales avec décision native. Upstream absent, statut nul, BYPASS, EXPIRED, STALE, UPDATING et REVALIDATED sont exclus du ratio. Une requête normalement non cachée ne devient pas MISS. La supervision seule peut créer SHM sans purge de fond. En 32 bits, l’âge couvre moins d’environ 24,9 jours ; une différence d’horloge signée négative est ramenée à zéro.

## `cache_purge_traffic_class`

```
Syntax:  cache_purge_traffic_class $variable name [name [name]];
Default: not configured
Context: http
```

Répartit les compteurs `responses.hit` et `responses.miss` par classe de trafic. La variable est actualisée et lue en phase log pour chaque requête principale comptabilisée ; les variables non cacheables telles que `$upstream_http_*` sont ainsi évaluées après réception des en-têtes upstream. La classification peut utiliser `map`, `geo`, un en-tête ou l’adresse du client.

Les valeurs sans correspondance ne sont ajoutées qu’aux totaux. Les compteurs par classe sont donc des sous-ensembles de `responses.hit` et `responses.miss`. La correspondance est exacte et sensible à la casse ; seules les requêtes principales avec une décision native HIT ou MISS sont comptées.

Le premier paramètre doit être une variable simple (`$variable` ou `${variable}`). Les noms doivent contenir de 1 à 32 caractères, être uniques et n’utiliser que lettres, chiffres, `_` et `-`. La directive apparaît une fois et accepte au plus trois noms. Un avertissement est journalisé en l’absence de location `cache_purge_queue_status`.

La zone de mémoire partagée conserve trois emplacements de classe au fil des reloads. Réordonner ou retirer un nom ne déplace pas ses compteurs. Un reload nécessitant un quatrième nom distinct est refusé ; `nginx -t` ne détecte pas cette limite. Un redémarrage complet de NGINX libère les emplacements.
<a id="cache_purge_legacy_status"></a>

## `cache_purge_legacy_status`

```
Syntax:  cache_purge_legacy_status on | off;
Default: — (obsolete; ignored)
Context: http
```

Directive obsolète, acceptée uniquement pour la migration des configurations. Les deux valeurs produisent un avertissement et sont ignorées ; supprimez la directive. Les valeurs invalides sont rejetées. Une absence de correspondance synchrone renvoie `200 no_match`, un nettoyage physique accepté `202 accepted`, une invalidation de génération publiée `200 invalidated`. Le choix entre `412` et `404` disparaît. Voir le [contrat HTTP](../HTTP_RESPONSES.md).

<a id="cache_purge_vary_aware"></a>

## `cache_purge_vary_aware`

```
Syntax:  cache_purge_vary_aware on | off;
Default: off
Context: http
```

Avec `on`, une purge exacte réussie supprime le fichier principal puis parcourt le cache pour supprimer les fichiers portant la même chaîne `KEY:`. Cela couvre `Vary` et `gzip_vary`, sur des chemins distincts partageant la clé logique. L’octet suivant doit être `\n`, évitant une simple correspondance de préfixe.

Désactivé par défaut car chaque purge exacte ajoute un parcours complet. À activer pour plusieurs représentations `Vary`/`gzip_vary`. Le parcours a aussi lieu si l’entrée principale est déjà absente. Les jokers et `purge_all` couvrent déjà les variantes. Les clés Vary exactes sont sensibles à la casse et limitées à 511 octets ; au-delà, `400 invalid_selector` est renvoyé avant toute suppression.

L’invalidation par générations couvre toutes les représentations de la clé sans cette option.

<a id="cache_purge_namespace"></a>

## `cache_purge_namespace`

```text
Syntax:  cache_purge_namespace <name> <size> <state-directory>;
Default: none
Context: http
```

Regroupe des clés logiques qui partagent des règles d’invalidation. Déclarez l’espace de noms avant de l’utiliser dans `cache_purge_key`. Son nom doit contenir 1 à 32 lettres ASCII, chiffres, `_` ou `-`. La taille de la mémoire partagée doit être d’au moins huit pages ; cette allocation est distincte de la file de nettoyage, et déclarer un espace de noms crée aussi la file de tâches. Chaque espace de noms doit utiliser un répertoire d’état distinct : une orthographe en double est refusée à la configuration, et deux espaces de noms qui se résolvent vers le même répertoire (par un lien symbolique ou un bind mount) abandonnent le démarrage avec un retour arrière. Changer la taille, le chemin ou le nom, ou ajouter ou retirer un espace de noms, exige un redémarrage complet ; un reload qui l’essaie est refusé et l’ancienne configuration continue de servir.

Le répertoire d’état conserve l’époque et les règles de l’espace de noms entre les redémarrages. Il n’est utilisé que tant que le master peut lui faire confiance ; voir [exigences de confiance](#namespace-trust-requirements) et [modes dégradé et désactivé](#namespace-degraded-and-disabled-modes). Le contrat de redémarrage lui-même est décrit dans [opérations](OPERATIONS.fr.md#the-clean-restart-contract).

<a id="namespace-state-directory-layout"></a>

### Disposition du répertoire d’état

Le chemin est normalisé à la configuration : les séparateurs répétés sont fusionnés, le séparateur final est retiré et les composants `.` ou `..` sont refusés, de sorte que l’enregistrement de lignée est toujours un vrai voisin du répertoire. Sous POSIX, le master crée le répertoire avec le mode `0700` s’il manque et ne l’enregistre jamais dans les chemins que NGINX confie à l’utilisateur worker. Sous Windows, il est créé par les chemins NGINX.

| Fichier | Propriétaire et mode | Rôle |
|---|---|---|
| `<state-directory>/` | master, `0700` | Répertoire ; chaque fichier qu’il contient est atteint relativement au descripteur que le master a vérifié au démarrage |
| `<state-directory>/<hex(name)>.state` | master, `0600` | Instantané de l’époque, des compteurs et des règles ; le nom est le nom de l’espace de noms encodé en hexadécimal |
| `<state-directory>/<hex(name)>.running` | master, `0600` | Marqueur dirty : présent tant qu’une exécution est active ou ne s’est pas terminée proprement |
| `<state-directory>/<10 chiffres décimaux>` | master, `0600` | Marqueur d’époque ; créé avec `O_EXCL` et synchronisé par fsync avant l’utilisation d’une nouvelle époque |
| `<state-directory>/.lock` | master, `0600` | Verrou d’écriture Linux open-file-description détenu par le master vivant |
| `<state-directory>.p4-lineage` | master, `0600` | Enregistrement de lignée du côté de confiance dans le répertoire parent |
| `/var/lib/ngx-cache-purge/<sha1-hex du chemin d’état>.lease` | master, `0600` | Bail de restauration prévalidé dans le répertoire de contrôle du module |

Les deux fichiers extérieurs au répertoire d’état ne sont pas atteints par ce descripteur. L’enregistrement de lignée est ouvert par son chemin absolu, mais seulement une fois que le répertoire parent du répertoire d’état a passé le contrôle de confidentialité du master, avec `O_NOFOLLOW`, et il est vérifié par `fstat` (un fichier ordinaire appartenant au master, à lien unique, sans permission pour le groupe ni les autres, avec la longueur exacte de l’enregistrement). Le bail est protégé de la même manière une fois que le répertoire de contrôle a passé son contrôle de confiance.

Le répertoire de contrôle `/var/lib/ngx-cache-purge` est créé avec le mode `0700` à la première utilisation, est indépendant du répertoire d’état et doit vivre sur l’hôte local du master. Gardez le répertoire d’état hors des répertoires de cache et temporaires et conservez-le tant que le cache peut exister. Conservez en particulier les marqueurs d’époque : ce sont eux qui empêchent un démarrage à froid ultérieur de tirer une époque que portent encore d’anciens fichiers de cache.

<a id="namespace-trust-requirements"></a>

### Exigences de confiance

La confiance est décidée au démarrage d’après les privilèges réels, jamais d’après une étiquette comme « rootless » :

- **Utilisateurs distincts.** Le master et ses workers doivent s’exécuter sous des utilisateurs distincts. Un master non root ne peut pas changer d’utilisateur, ses workers partagent donc toujours son UID ; un master root avec `user root` aussi. Dans un déploiement à UID identique, un worker peut falsifier l’instantané, les marqueurs d’époque et leurs sommes de contrôle ; l’espace de noms ne restaure donc jamais rien et ne publie jamais d’instantané. Il ne s’exécute sans persistance (une époque aléatoire neuve en mémoire, invalidation gardée en mémoire, aucun état restaurable n’est écrit) que tant que l’enregistrement de lignée de confiance peut être révoqué, c’est-à-dire tant que le répertoire parent du répertoire d’état est privé au master ; sinon le cache est désactivé et les requêtes sont transmises à l’origine. La cause est `same-uid` dans les deux cas, avec `persistence: "degraded"` ou `"disabled"`. Il n’existe aucun opt-in.
- **Répertoire d’état.** Appartient à l’utilisateur qui exécute le master et n’est pas accessible en écriture au groupe ni aux autres. Le master l’ouvre sans suivre un lien symbolique, enregistre le périphérique et l’inode et ancre à ce descripteur chaque opération ultérieure sur ses fichiers ; les autres bits de permission sont resserrés à `0700`. Une violation dégrade l’espace de noms (`state-directory`) ; corrigez le propriétaire et le mode puis redémarrez. Rendez une seule fois à l’utilisateur du master tout répertoire qu’une ancienne version aurait laissé appartenir à l’utilisateur worker, par exemple `chown <master-user> <state-directory> && chmod 0700 <state-directory>`. Les volumes montés qui remappent les propriétaires doivent présenter au master la même propriété.
- **Répertoire parent.** Le répertoire parent du répertoire d’état contient l’enregistrement de lignée et doit appartenir au master et n’être accessible en écriture ni au groupe ni aux autres. Sinon la restauration automatique ne peut jamais être révoquée, et le cache de l’espace de noms est désactivé (`parent-directory`) au lieu de servir un état auquel on ne peut pas se fier.
- **Répertoire de contrôle.** `/var/lib/ngx-cache-purge` et son répertoire parent doivent appartenir au master et n’être accessibles en écriture ni au groupe ni aux autres. L’exécution doit y publier un bail RUNNING avant d’accepter sa première mutation ; si elle ne le peut pas, le cache est désactivé (`control-directory`).
- **Fichier de verrou.** `.lock` doit être un fichier ordinaire appartenant au master, sans lien dur et sans permission pour le groupe ni les autres ; toute autre situation dégrade l’espace de noms (`state-lock`).
- **Ancêtres.** Le chemin de contrôle, le chemin d’état, leurs parents et tout ancêtre pertinent doivent rester non accessibles en écriture à un attaquant pendant toute la durée de vie du cache. Un worker ordinaire entièrement compromis ne doit obtenir aucun chemin pour les écrire.
- **Règles en mémoire partagée.** L’époque, les compteurs de génération et le trie de règles vivent en mémoire partagée, où chaque worker peut écrire. Le master les écrit dans l’instantané tels quels à l’arrêt et ne peut pas distinguer un PURGE légitime d’une modification faite par un worker compromis ; les exigences ci-dessus protègent donc les fichiers persistants, pas leur contenu. Réinitialisez l’état après toute compromission d’un worker (voir le [guide de migration](MIGRATION.fr.md#resetting-and-recovering-namespace-state)) ; sinon le prochain arrêt propre rend persistante toute modification faite là par le worker et le prochain démarrage la restaure comme fiable.

Le code rejette les chemins actuellement non fiables et sert en mode dégradé ou désactivé. Il ne détecte pas un retour arrière historique : une paire instantané-enregistrement réécrite par un attaquant équivalent au master, ou un état complet remis en arrière hors de la frontière supposée, passe inaperçue, et la restauration automatique fait de nouveau confiance à un chemin dès que ses permissions semblent correctes. Réparer les permissions n’est donc pas une procédure de récupération ; après une telle violation, réinitialisez l’état ou configurez un chemin d’état réellement neuf (voir le [guide de migration](MIGRATION.fr.md#resetting-and-recovering-namespace-state)). Une ancre de confiance non annulable sort du cadre de ce module.

<a id="namespace-degraded-and-disabled-modes"></a>

### Modes dégradé et désactivé

Les problèmes de persistance n’arrêtent jamais NGINX, à une exception étroite près qui n’est pas un problème de persistance : lorsque le masque de signaux du master ne peut pas être restauré après le blocage des signaux pour le watchdog, le processus journalise `[emerg]` et se termine avec le statut 2 (voir [exploitation](OPERATIONS.fr.md#shutdown-early-and-final-snapshots)). Chaque espace de noms rapporte son mode dans la [réponse de statut](#cache_purge_queue_status) : un espace de noms sain n’affiche aucun des champs ; sinon `persistence` vaut `degraded` ou `disabled` et `degraded_reason` nomme la cause.

| `degraded_reason` | Déclencheur | Effet |
|---|---|---|
| `same-uid` | Le master et les workers partagent un UID | Ne restaure jamais rien et ne publie jamais d’instantané ; sans persistance avec une époque neuve en mémoire tant que l’enregistrement de lignée peut être révoqué, sinon cache désactivé avec la même cause |
| `state-directory` | Le répertoire d’état ne peut pas être créé ou ouvert, n’est pas un répertoire, ou son propriétaire ou son mode est incorrect ; ou un marqueur dirty ou d’époque n’a pas pu être créé ou prouvé durable | Sans persistance ; cache désactivé lorsqu’un marqueur n’a pas pu être prouvé durable |
| `state-lock` | Pas de backend de verrou OFD sur cette plateforme, ou le fichier de verrou n’est pas un fichier ordinaire de confiance à lien unique appartenant au master | Sans persistance. Un binaire Windows ne signale jamais cette cause : son contrôle préalable et son étape de verrou sont exclus à la compilation et l’espace de noms est rapporté comme actif sans jamais rien restaurer (voir [portée des plateformes](OPERATIONS.fr.md#trust-model)) |
| `lock-contention` | Un autre master vivant détient le verrou d’état (mise à niveau binaire, second conteneur) | Cache désactivé pour le reste de la vie de ce master ; les requêtes sont transmises à l’origine ; seul un redémarrage complet le réactive (voir le [guide de migration](MIGRATION.fr.md#binary-upgrade)) |
| `no-entropy` | Le CSPRNG du système d’exploitation n’a fourni aucun aléa | Cache désactivé ; les requêtes sont transmises à l’origine |
| `parent-directory` | Le répertoire parent du répertoire d’état n’est pas privé au master | Cache désactivé ; les requêtes sont transmises à l’origine ; un marqueur dirty est laissé pour qu’une réparation ultérieure des permissions ne restaure pas l’ancien instantané |
| `control-directory` | Un bail RUNNING n’a pas pu être publié dans le répertoire de contrôle | Cache désactivé ; les requêtes sont transmises à l’origine |
| `snapshot-io` | Une allocation mémoire a échoué pendant l’analyse en mémoire d’un instantané qui avait passé les contrôles de bail et de lignée | Sans persistance. Un instantané qui échoue à un contrôle de lien, de propriétaire, de mode, de longueur, de format ou de somme de contrôle est au contraire refusé avec un `[warn]` et un démarrage à froid, et ne produit jamais cette cause ; aucun test ne la couvre |
| `watchdog` | Le watchdog d’arrêt n’a pas pu être créé ou redémarré | Sans persistance : ni un instantané anticipé ni un instantané final n’est écrit et le démarrage suivant est à froid ; cache désactivé au contraire lorsque l’enregistrement de lignée ne peut pas être révoqué |

Chaque résultat `degraded`, au démarrage ou après une rétrogradation à l’exécution, passe par la même étape de révocation avant que l’espace de noms ne serve : l’exécution empoisonne l’enregistrement de lignée et, lorsqu’elle ne le peut pas — le répertoire parent du répertoire d’état n’est pas privé au master, ou l’enregistrement ne peut pas être écrit —, le cache est désactivé au contraire et la cause est conservée. `same-uid`, `watchdog` et chaque autre cause dégradée peuvent donc aussi apparaître avec `persistence: "disabled"`. En mode `degraded`, l’espace de noms sert et invalide depuis la mémoire : PURGE et REFRESH continuent de fonctionner, aucun instantané n’est écrit et le démarrage suivant est à froid. En mode `disabled`, le cache de l’espace de noms est coupé : le module ajoute `$cache_purge_namespace_bypass` à `proxy_cache_bypass` et `proxy_cache_no_cache` (et à leurs équivalents FastCGI, SCGI et uWSGI) de chaque location qui lie un espace de noms à un cache ; la valeur vaut `1` seulement tant que l’espace de noms est désactivé, et chaque requête est alors transmise à l’origine sans lire ni écrire d’entrées de cache. PURGE et REFRESH répondent `500 cache_unavailable`. L’origine voit chaque requête jusqu’au redémarrage de nginx. Un mode décidé au démarrage reste valable pour toute l’exécution, y compris entre les reloads : un reload ne réévalue jamais l’environnement, donc un espace de noms à UID identique, au répertoire non fiable ou sans entropie conserve son mode, sa cause et son époque en mémoire et ne reprend ni les écritures d’instantanés ni le cache avant qu’un redémarrage complet ne décide à nouveau.

<a id="namespace-restore-rotation-and-reset"></a>

### Restauration, rotation et réinitialisation

Au démarrage, le master restaure `<hex(name)>.state` seulement si toutes ces conditions tiennent : aucun marqueur dirty n’existe ; un bail CLEAN du répertoire de contrôle désigne exactement ce chemin d’état, cette époque, ce serial et cette baseline ; le répertoire parent est privé au master ; l’instantané et l’enregistrement de lignée sont des fichiers ordinaires à lien unique appartenant au master, sans permission pour le groupe ni les autres ; l’empreinte SHA-1 de l’enregistrement sur l’instantané complet et ses champs d’en-tête correspond ; et l’instantané passe la validation complète du format dans un modèle temporaire privé avant qu’un état partagé soit touché. Toute violation — même avec une CRC32 recalculée — est refusée bruyamment avec le contrat nommé, démarre à froid avec une époque neuve et ne restaure jamais partiellement. Sinon l’espace de noms démarre à froid, continue de servir et journalise un `[warn]` qui nomme la récupération par l’opérateur. Un marqueur dirty signifie que l’exécution précédente n’a pas validé : l’époque tourne pour que chaque entrée de cache existante devienne inaccessible, et les entrées invalidées restent inaccessibles. Quand les deux candidats d’époque exclusifs entrent en collision avec des marqueurs préexistants, le cache est désactivé plutôt que de cacher sous une époque en conflit.

L’instantané détecte la corruption par une CRC32 mais pas la falsification ; le SHA-1 de l’enregistrement de lignée lie l’instantané complet, si bien qu’un corps remplacé ne peut pas passer tant que l’enregistrement reste de confiance. Aucun des deux n’est une authentification face à un écrivain à UID identique : ce déploiement ne persiste jamais, et un attaquant équivalent au master est hors de la frontière. Une exécution dégradée révoque la restauration automatique avant de servir en empoisonnant l’enregistrement de lignée (un enregistrement qui n’autorise jamais la restauration) ; si elle ne le peut pas, le cache est désactivé. Le module ne supprime jamais l’instantané ni l’enregistrement de lignée.

La frontière de réinitialisation est uniforme : supprimer seulement les fichiers d’état ou seulement le bail ne restaure jamais l’ancien instantané (l’exécution refusée démarre à froid et les redémarrages à chaud reprennent après sa propre validation propre) ; supprimer les fichiers d’état et l’enregistrement de bail, ou configurer un chemin d’état réellement neuf, réinitialise tout immédiatement. La procédure figure dans le [guide de migration](MIGRATION.fr.md#resetting-and-recovering-namespace-state).

### Arrêt

Le contrat de redémarrage est documenté dans [opérations](OPERATIONS.fr.md#the-clean-restart-contract) : un instantané anticipé borné et de meilleur effort dans un master au premier plan ou en mode processus unique, un instantané final à la sortie du master, et aucune promesse pour un SIGKILL arbitraire. `nginx -t` et `nginx -T` ne valident que la configuration : ils ne verrouillent, ne restaurent, ne font pas tourner, ne créent ni ne suppriment aucun état et ne démarrent pas le watchdog.

Un instantané dont les règles ne tiennent pas dans la zone partagée configurée garde l’espace de noms persistant, fait tourner l’époque pour invalider chaque entrée de cache existante et journalise une `[alert]` ; augmentez `cache_purge_namespace` et redémarrez nginx. Un échec d’allocation de règles à l’exécution réinitialise l’espace de noms et renvoie `507 namespace_full` (`refresh_namespace_full` pour REFRESH).

<a id="cache_purge_key"></a>

## `cache_purge_key`

```text
Syntax:  cache_purge_key <namespace> "<logical-key-expression>";
Default: none; inherited when configured
Context: http, server, location
```

Lie le location à un espace existant et expose `$cache_purge_key`. Cette variable doit être la totalité de `proxy_cache_key`, `fastcgi_cache_key`, `scgi_cache_key` ou `uwsgi_cache_key`, y compris dans le location PURGE distinct. Une clé native développée différente de la clé générée fait échouer PURGE avec `500`, sans prétendre à une invalidation stricte. Ne référencez pas `$cache_purge_key` dans sa propre expression. Maximum logique : 8096 octets. Un PURGE dont l’expression se développe en chaîne vide (par exemple `"$arg_v"` sans l’argument) est rejeté avec `400 empty_selector` ; seuls `*` et `purge_all` sélectionnent tout l’espace. De plus, toutes les requêtes dont l’expression est vide partagent une même entrée de cache ; incluez dans l’expression une partie non vide, comme l’URI. Ne liez que les locations participants si les autres gardent l’ancien fonctionnement ; aucun `off` n’annule une liaison héritée.

<a id="proxy_cache_refresh"></a>

## `proxy_cache_refresh`

```text
Syntax:  proxy_cache_refresh <zone> "<native-key-expression>";
Default: off
Context: location
```

Crée un endpoint REFRESH explicite réservé aux requêtes principales ; autres méthodes : `405`. Nécessite liaison `cache_purge_key`, expression native `$cache_purge_key` et profil refresh. La clé logique développée sélectionne une clé exacte, un préfixe terminé par `*` ou `*` pour l’espace sur ce chemin. Protégez le location par accès/authentification natifs. REFRESH ne couvre que proxy ; PURGE conserve les quatre protocoles.

<a id="cache_purge_refresh_profile"></a>

## `cache_purge_refresh_profile`

```text
Syntax:  cache_purge_refresh_profile <internal-uri> <logical-key-prefix>;
Default: none
Context: location
```

Associe une représentation connue à un location proxy interne littéral. Retirer le préfixe exact sensible à la casse doit laisser une URI d’origine commençant par `/`, paramètres et échappements conservés. Le module ne devine pas l’hôte et ne cherche pas `://` dans la clé. Le destinataire doit avoir `internal`, cache désactivé, transmission des en-têtes/corps désactivée, méthode HEAD, Host littéral non vide et en-têtes de représentation littéraux. Les deux en-têtes conditionnels utilisent exactement `$cache_purge_refresh_etag` et `$cache_purge_refresh_last_modified` ; `$cache_purge_refresh_uri` fournit l’URI à `proxy_pass`. Ces trois variables pures ne sont pertinentes que dans les sondes. Les vérifications passent en preaccess, redirections internes comprises. L’administrateur garantit la représentation d’origine correspondant à la clé ; Vary est ignoré, faute d’en-têtes originaux dans les métadonnées natives.

Configurez `proxy_intercept_errors off` dans la sonde ; une interception héritée est rejetée afin qu’une erreur d’origine ne devienne pas un succès invalidant.

<a id="cache_purge_refresh_timeout"></a>

## `cache_purge_refresh_timeout`

```text
Syntax:  cache_purge_refresh_timeout <time>;
Default: 10s
Context: http, server, location
Range:   1ms .. 1h
```

Borne l’envoi de nouveaux scans/sondes par page, attente du scanner comprise. À expiration, le nouveau travail cesse et la réponse devient incomplète. Un HEAD actif termine selon `proxy_connect_timeout`, `proxy_send_timeout` et `proxy_read_timeout`, à configurer explicitement. Ce n’est ni une échéance absolue de réponse ni une interruption de syscall. Déconnexion et arrêt gracieux cessent les envois, en gardant la mémoire du thread actif jusqu’à sa fin native.

<a id="cache_purge_refresh_batch"></a>

## `cache_purge_refresh_batch`

```text
Syntax:  cache_purge_refresh_batch <number>;
Default: 32
Context: http, server, location
Range:   1 .. 256
```

Fixe le nombre d'entrées correspondantes qu'une page REFRESH collecte avant de répondre. Une page commence toujours son parcours à la racine du cache : un sélecteur couvrant de nombreuses entrées est donc réparti sur plusieurs pages, et les répertoires restants sont reparcourus à chaque page. Un lot plus grand réduit le nombre de pages et les parcours répétés, au prix d'une mémoire par requête plus élevée.
