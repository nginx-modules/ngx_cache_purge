# ngx_cache_purge

[README](README.fr.md) · [Directives](DIRECTIVES.fr.md)

<a id="execution-model"></a>

## Modèle d’exécution

Une **tâche** est une opération joker ou `purge_all`. Un **lot** compte les tâches traitées par un worker avant une pause. Une **tranche** est une étape bornée du parcours incrémental ; une tâche peut en nécessiter plusieurs.

Avec les générations, un balayage physique par chemin et espace de noms regroupe les invalidations acceptées. Les pages REFRESH sont des opérations HTTP distinctes, pas des tâches de la file de purge.

Un espace de noms regroupe des clés qui partagent des règles d’invalidation. Son époque, ses compteurs de génération et ses règles vivent en mémoire partagée. Un redémarrage complet remettrait chaque clé à la génération 1 et rendrait inaccessible chaque fichier de cache existant ; le module peut donc les persister dans un répertoire d’état et les restaurer au démarrage suivant — mais seulement quand l’état persisté est démontrablement de confiance. Partager un espace de noms entre plusieurs chemins de cache partage l’invalidation, alors que le nettoyage ne vise que le chemin adressé. Voir [réglage des performances](#performance-tuning) avant le déploiement.

| Requête et configuration | Parcours des fichiers | Fin HTTP |
|---|---|---|
| Clé exacte historique, avec ou sans Vary | Worker de la requête ; Vary ajoute un parcours | Après l’opération |
| Joker ou `purge_all`, file désactivée | Worker de la requête, parcours synchrone | Après le parcours |
| Tâche en arrière-plan, pool choisi | Une tâche de pool par worker à la fois | `202` après admission |
| Tâche en arrière-plan sans pool utilisable | Boucle du worker, tranches incrémentales | `202` après mise en file |
| Capacité/allocation épuisée | Attente d’admission, sans parcours lié à la requête | `202` après admission |
| PURGE par générations, toute clé | Balayage différé de l’espace ; aucune ouverture/suppression de cache dans la requête | `200 invalidated` après publication et admission |
| Endpoint REFRESH | Balayage borné et jusqu’à 32 sondes HEAD séquentielles | JSON `200` avec fin et continuation |

Les lignes sans générations décrivent le fonctionnement historique. Une requête par générations attendant de la capacité renvoie `200` après admission, pas `202`.

Une tranche s’arrête après au plus 64 itérations ou dès qu’elle observe 5 ms écoulées, entrées ignorées et fins de répertoire comprises. Cela ne borne pas la durée d’un appel système isolé.

Pour transférer les E/S de fond aux threads, compilez avec `--with-threads` et déclarez un pool du noyau en contexte **main**, hors de `http` :

```nginx
thread_pool default threads=2;
```

`cache_purge_thread_pool <name>` choisit un pool existant dans `http`, `server` ou `location`. Par défaut, `default` est créé par NGINX avec ses paramètres standards s’il est référencé sans déclaration. Les autres noms nécessitent `thread_pool`. Le choix est hérité ; la première requête admise choisit l’exécuteur du travail regroupé. Chaque worker a ses pools. Un pool plein entraîne un nouvel envoi après 10 ms en conservant la place d’admission, jamais un parcours synchrone. Sans threads, sous Windows, en mode monoprocessus ou après suppression au reload du pool d’une ancienne tâche, le curseur incrémental est utilisé.

REFRESH utilise ce pool pour un scanner supplémentaire par worker. Les sous-requêtes HTTP natives s’exécutent dans la boucle ; le thread d’E/S n’accède jamais à leur état.

File et index utilisent le mutex slab pour leurs modifications structurelles. Admission et callbacks de fond utilisent trylock et réessaient par temporisateur. Tâches en attente **et actives** restent dans une rbtree de chaînes du noyau par chemin ; la comparaison des clés complètes résout les collisions. L’index coûte `O(log Q)` pour `Q` tâches inachevées ; chercher le chemin est linéaire dans le nombre de chemins enregistrés. Des listes `ngx_queue_t` suivent attente et activité. Le premier doublon actif demande une répétition, les suivants s’y regroupent. Après le passage actuel, elle rejoint la fin de file pour ne pas perdre une purge ultérieure. Des purges continues peuvent provoquer d’autres passages. La place n’est libérée qu’à la fin définitive. E/S et formatage des réponses restent hors verrou.

La rbtree ne déduplique que le nettoyage physique. Les règles de génération occupent des tries d’octets bornés dans une autre zone SHM. Un balayage strict a une identité d’index différente d’une tâche historique ; les décisions REFRESH empruntent le même nettoyage.

File pleine ou allocation impossible laisse la requête attendre avec temporisateur de 10 ms et gestion native de déconnexion. Requêtes et handlers de nettoyage restent dans leur worker ; aucun pointeur de requête en SHM. La lecture globale HTTP/2 et HTTP/3 reste active. La pression ne produit pas de 429/503 ; un petit PURGE déjà lu ne garantit pas TCP Zero Window. Les attentes consomment mémoire et connexions : utilisez les délais et politiques d’admission natifs pour votre budget.

Les tâches admises gardent clés, pools et protections temporaires lors des reloads ordinaires. Un doublon plus récent actualise la protection de l’attente ou de la prochaine répétition. Désactiver l’admission conserve les tâches admises. Un worker en arrêt gracieux termine son passage sans nouvelle tâche. Un arrêt rapide remet la tâche incrémentale inachevée en file sans terminer le parcours dans le hook de sortie. L’arrêt natif du pool gouverne la durée de vie des tâches déjà soumises.

Des époques PID/slot identifient les attributions. Chaque seconde, les workers vérifient au plus 64 entrées actives par passage et réaffectent les tâches du propriétaire terminé. Cela récupère les tâches abandonnées, sans journal transactionnel. Un crash pendant une modification de liste ou slab peut corrompre l’état et imposer un redémarrage ; des suppressions précédant le crash peuvent manquer dans les métriques. Attentes et répétitions nécessitent un worker actif : videz la file avant arrêt si leur achèvement importe. La file n’est pas durable.

Les structures internes ne forment pas une ABI de mise à niveau. Une compilation de structure différente impose un redémarrage complet, après drainage des tâches devant finir. Un reload de la même compilation réutilise la zone.

La suppression est best effort. `202` confirme l’admission, pas la suppression ; un passage terminé n’est pas un instantané atomique. Des requêtes concurrentes peuvent créer des entrées pendant ou après ; les erreurs sont journalisées. Jokers et purge complète suppriment sans actualiser synchroniquement chaque nœud natif. Purges exactes et Vary invalident les nœuds correspondants.

Un passage échoué est réessayé après 100 ms, 1 s et 10 s, au plus trois fois. Les tâches différées gardent leur place d’admission/déduplication tout en laissant avancer les autres. Un nouveau PURGE réinitialise cette fenêtre. Après épuisement, la tâche est retirée avec erreur journalisée ; consultez `cleanup.exhausted` et réessayez après réparation du stockage. L’invalidation reste effective malgré l’échec physique. Les fichiers absents sont des courses attendues ; les fichiers mal formés sont ignorés sans répétition infinie.

<a id="the-clean-restart-contract"></a>

### Le contrat de redémarrage propre

Le contrat est : ne restaurer que ce qui est de confiance, sinon démarrer à froid, ne jamais ressusciter.

- **Démarrage à froid.** Un démarrage qui ne trouve aucun instantané de confiance commence avec une époque neuve de dix chiffres issue du CSPRNG du système d’exploitation. Chaque fichier de cache existant de l’espace de noms reste inaccessible jusqu’à ce qu’il soit de nouveau demandé, si bien que l’origine voit des miss pour tout l’espace de noms jusqu’à ce que le cache soit chaud. Les entrées invalidées ne reviennent jamais : leurs fichiers portent l’ancienne époque ou une génération inférieure à la ligne de base restaurée.
- **Restauration à chaud.** Le master restaure `<hex(name)>.state` seulement si toutes ces conditions tiennent : aucun marqueur dirty `<hex(name)>.running` ; un bail de restauration CLEAN dans `/var/lib/ngx-cache-purge` désignant exactement ce chemin d’état, cette époque, ce serial et cette baseline ; un répertoire parent du répertoire d’état appartenant au master et non accessible en écriture au groupe ni aux autres ; une instantané et un enregistrement de lignée qui soient des fichiers ordinaires appartenant au master, avec un seul lien et sans permission pour le groupe ni les autres ; un enregistrement de lignée dont l’empreinte SHA-1 des octets complets de l’instantané et de ses champs d’en-tête correspond ; et une instantané qui passe la validation complète du format dans un modèle temporaire privé avant qu’un état partagé soit touché. Tout échec est journalisé avec son motif et l’espace de noms démarre à froid ; rien n’est restauré partiellement.
- **Un état non fiable ne ressuscite jamais.** Une exécution dégradée révoque la restauration automatique avant de servir en empoisonnant l’enregistrement de lignée ; une exécution qui ne peut pas publier un bail RUNNING avant sa première mutation ne cache pas du tout. Le module ne supprime jamais l’instantané ni l’enregistrement de lignée.
- **Pas d’époque sûre, pas de cache.** Quand aucune époque sûre ne peut être établie — pas d’aléa du système d’exploitation, un répertoire d’état inutilisable de façon durable, un second master vivant qui détient le verrou, un parent de lignée ou un répertoire de contrôle non fiables — le cache de l’espace de noms est désactivé et chaque requête est transmise à l’origine jusqu’au redémarrage de nginx. Il n’y a aucun repli sur un compteur prévisible.
- **La persistance n’arrête jamais nginx.** Chaque cas ci-dessus est journalisé et affiché dans la [réponse de statut](DIRECTIVES.fr.md#cache_purge_queue_status) comme `persistence: degraded` ou `disabled` avec un `degraded_reason` ; voir le [tableau des motifs](DIRECTIVES.fr.md#namespace-degraded-and-disabled-modes).

<a id="shutdown-early-and-final-snapshots"></a>

### Arrêt : instantanés anticipé et final

| Déploiement | Que se passe-t-il sur SIGTERM/SIGQUIT | Après un kill forcé |
|---|---|---|
| Master au premier plan (`daemon off`, par exemple un conteneur qui exécute nginx au premier plan) et mode processus unique | Un thread watchdog appartenant au master observe l’arrêt et prend un instantané anticipé borné et de meilleur effort pendant que les workers sortent encore ; la sortie finale du master valide à nouveau | Le CLEAN anticipé survit s’il a été mené à bien ; sinon le marqueur dirty reste et le démarrage suivant est à froid |
| `daemon on` par défaut | Le module ne démarre délibérément aucun watchdog dans un master démon, donc aucun instantané anticipé n’est pris ; seule la sortie finale du master valide. Lors d’un reload, il ne se rattache que tant qu’un thread watchdog d’une incarnation précédente tourne encore | Le démarrage suivant est à froid |

L’instantané anticipé est borné : au plus 50 tentatives espacées d’environ 100 ms (à peu près cinq secondes), pas de nouvelle tentative sans limite et pas d’E/S de fichier dans le gestionnaire de signal. La première tentative marque l’espace de noms comme draining : toute invalidation PURGE ou REFRESH ultérieure est rejetée et journalisée, et le client ne reçoit aucune réponse de succès, si bien qu’aucune mutation ne peut suivre l’instantané qui retire le marqueur dirty.

Les deux instantanés suivent un seul ordre de publication : instantané → enregistrement de lignée de confiance → bail CLEAN → retrait du marqueur running avec le fsync de son répertoire. Chaque fenêtre — écriture, fsync, close, rename, fsync de répertoire, publication de lignée ou de bail, retrait du marqueur — échoue de façon fermée (fail-closed) : le marqueur dirty reste ou est restauré, et une publication échouée ne signale jamais un état propre validé.

| Instantané anticipé | Instantané final | Résultat pour le démarrage suivant |
|---|---|---|
| ok | ok | redémarrage CLEAN normal |
| ok | échec | le CLEAN anticipé est conservé ; le marqueur dirty n’est pas recréé |
| échec | ok | l’instantané final le couvre |
| échec | échec | aucun CLEAN de confiance ; le démarrage suivant fait tourner l’époque |

Un `<hex(name)>.*.tmp` périmé laissé par un plantage est balayé au démarrage suivant sous le verrou d’état. Un SIGKILL arbitraire n’est couvert par aucune promesse : un kill pendant un instantané laisse au pire un fichier temporaire et le marqueur dirty, et le démarrage suivant est à froid. Seuls les points de validation et les instants d’échec testés sont fail-closed.

`nginx -t` et `nginx -T` ne créent jamais de watchdog, n’enregistrent aucun gestionnaire atfork et n’écrivent aucun état persisté. Un reload conserve l’état de l’espace de noms en mémoire partagée, le master conserve ses descripteurs, les nouveaux workers et assistants de cache referment leurs descripteurs hérités, et dans une exécution qui a un watchdog (master au premier plan ou mode processus unique), le cycle le plus récent lui est publié. Une rétrogradation à l’exécution, par exemple un watchdog qui ne peut pas être relancé après un fork, révoque la restauration pour le reste de l’exécution : elle dégrade l’espace de noms, ou désactive son cache lorsque l’enregistrement de lignée ne peut pas être révoqué, et dans les deux cas plus aucun instantané anticipé ni final n’est écrit pour lui.

Une exception étroite à « la persistance n’arrête jamais nginx » : le master bloque tous les signaux seulement autour de la création du thread watchdog et restaure toujours le masque précédent. Si le masque ne peut toujours pas être restauré après une nouvelle tentative bornée, le processus journalise `[emerg]` et se termine avec le statut 2, car un nginx en mode processus unique qui continuerait avec TERM/HUP bloqués ne pourrait plus jamais être arrêté ni rechargé. Il s’agit d’un état de contrôle de processus irrécupérable, pas d’une politique d’échec de persistance ; l’indisponibilité ordinaire du watchdog dégrade toujours et continue de servir.

<a id="mutation-commits-and-snapshots"></a>

### Validations de mutation et instantanés

Une invalidation de génération est une séquence durable, pas un simple stockage : elle commence sous le verrou de l’espace de noms, avance le serial, applique le changement de règle (une règle exacte ou par préfixe, ou la réinitialisation de tout l’espace), publie la génération qui rend la règle visible pour les recherches, puis valide. L’état partagé consigne les preuves de validation — `committed_serial`, `mutation_in_progress`, `poisoned`, visibles dans la [réponse de statut](DIRECTIVES.fr.md#cache_purge_queue_status) — et chaque instantané les consulte avant de se publier : tant qu’une mutation est inachevée, aucun instantané ne peut se publier propre. La tentative anticipée refuse seulement ; la tentative finale refuse et verrouille `poisoned`, car les workers ont disparu et des preuves inachevées signifient un mutateur mort. Un worker tué entre les étapes durables laisse donc des preuves qui maintiennent le marqueur dirty en place, et le démarrage suivant fait tourner l’époque au lieu de jamais révoquer une entrée invalidée.

Les étapes réacquièrent entre elles le verrou de l’espace de noms, si bien qu’un worker tué au milieu d’une mutation libère le verrou au lieu de bloquer l’espace de noms. Un blocage reste hors du champ par conception : les mutex de zone partagée de nginx ne sont pas robustes, donc un processus tué alors qu’il détient le mutex d’admission ou celui de l’espace de noms laisse ce mutex verrouillé jusqu’à un redémarrage complet. Cet état n’est pas récupéré et il n’est pas prétendu qu’il l’est ; le marqueur dirty fait toujours échouer le démarrage suivant en mode fermé.

<a id="trust-model"></a>

### Modèle de confiance

- **Privilèges réels, pas d’étiquettes.** La confiance est décidée d’après l’UID effectif du master et l’utilisateur worker de la configuration core. Un master non root ne peut pas changer d’utilisateur, donc ses workers partagent toujours son UID ; un master root avec `user root` aussi. Un master et des workers de même UID n’ont aucun domaine de confiance distinct, et il n’existe aucun opt-in : une telle exécution ne restaure jamais rien et ne publie jamais d’instantané. Elle ne s’exécute sans persistance (une époque neuve en mémoire, invalidation gardée en mémoire, aucun état restaurable n’est écrit) que tant que l’enregistrement de lignée peut être révoqué, c’est-à-dire tant que le répertoire parent du répertoire d’état appartient au master et n’est pas accessible en écriture au groupe ni aux autres. Sinon le cache est désactivé et les requêtes sont transmises à l’origine, avec la cause toujours affichée comme `same-uid` et `persistence: "disabled"`. Un worker ordinaire entièrement compromis n’obtient aucun canal vers un master root : il ne détient aucun descripteur vers le répertoire d’état après `init_process`, ne peut pas déverrouiller ce qu’il ne détient plus et ne peut pas maintenir le verrou actif après la sortie du master.
- **Chemins protégés.** Le répertoire d’état, son répertoire parent (qui contient l’enregistrement de lignée), le répertoire de contrôle `/var/lib/ngx-cache-purge` et son parent, ainsi que tout ancêtre pertinent doivent rester non accessibles en écriture à un attaquant pendant toute la durée de vie du cache. Le code rejette les chemins actuellement non fiables ; il ne détecte pas, et ne peut pas détecter, un retour arrière complet effectué hors de la frontière supposée. Après toute violation de ce type, l’opérateur doit réinitialiser l’état ou utiliser un nouveau chemin (voir le [guide de migration](MIGRATION.fr.md#resetting-and-recovering-namespace-state)) ; réparer les permissions ne suffit pas comme procédure de récupération, et une ancre de confiance non annulable sort du cadre.
- **Intégrité de la lignée, pas d’authentification.** L’enregistrement de lignée lie l’instantané complet avec une chaîne SHA-1 sur un seul tampon. Il détecte un corps remplacé ou remis en arrière écrit depuis l’intérieur du répertoire d’état ; ce n’est pas une authentification face à un écrivain malveillant de même UID, qui n’obtient dès le départ aucun espace de noms restaurable.
- **Ce que la frontière ne protège pas : les règles elles-mêmes.** Les règles, l’époque et les compteurs de génération vivent en mémoire partagée, où chaque worker peut écrire. Un arrêt propre les rend persistantes telles quelles, et le master ne peut pas distinguer un PURGE légitime d’une modification faite par un worker compromis. Réinitialisez l’état après toute compromission d’un worker (voir le [guide de migration](MIGRATION.fr.md#resetting-and-recovering-namespace-state)) ; sinon le prochain démarrage restaure les règles modifiées comme fiables.
- **Verrous OFD Linux.** Le master prend un verrou exclusif open-file-description sur `<state-directory>/.lock` et conserve les descripteurs du répertoire d’état et du verrou pendant toute l’exécution ; les workers, le gestionnaire de cache et le chargeur de cache ne font que fermer les descripteurs hérités. OFD ne couvre que le verrouillage et la durée de vie de la description de fichier ouverte, et n’offre aucune garantie de plateforme plus large. Il n’y a aucun repli sur un verrou de processus hérité ni aucun processus de verrouillage séparé : sans le backend de descripteur ancré ou le backend OFD, l’espace de noms s’exécute sans persistance. Un second master vivant (mise à niveau binaire, second conteneur) désactive le cache de l’espace de noms pendant toute la vie de ce master au lieu de risquer deux écrivains. Rien ne le réactive à l’exécution, même après la fin du premier master et la libération du verrou ; seul un master qui démarre après la fin du précédent restaure normalement (voir le [guide de migration](MIGRATION.fr.md#binary-upgrade)).
- **Descripteurs retenus.** Un worker qui, d’une manière ou d’une autre, aurait conservé une copie du descripteur de verrou hérité avant l’exécution d’`init_process` pourrait maintenir le verrou actif après la sortie du master. Le verrou reste alors détenu jusqu’à la disparition de ce processus ; un master qui démarre d’ici là le trouve détenu et fonctionne avec son cache désactivé (`lock-contention`) pendant toute sa vie, si bien qu’un redémarrage complet reste nécessaire. Cette fenêtre se situe avant le traitement de toute requête, et le cgroup d’un conteneur récupère les processus restants ; un déploiement sur un hôte l’accepte comme risque résiduel.
- **Plateformes prises en charge.** La persistance est implémentée pour Linux avec le backend relatif au descripteur et les verrous OFD. Sur les autres plateformes POSIX, un espace de noms s’exécute sans persistance. Sous Windows, la vérification préalable de confiance, l’étape de verrou, les contrôles de lignée et de bail ainsi que la restauration sont exclus à la compilation, et Windows est hors du contrat de persistance pris en charge. Tel qu’il est construit, un espace de noms Windows démarre donc comme actif et son entrée de statut n’affiche aucun champ `persistence`, mais rien n’est jamais restauré, tandis qu’un instantané est encore écrit à l’arrêt. Ceci décrit le binaire, pas un comportement pris en charge.
- **Exclusions.** L’état partagé entre différentes versions du module et les systèmes de fichiers réseau sortent de la garantie de confiance ; un reload qui rencontre une autre disposition d’état partagé ou un instantané d’une autre version de format est refusé plutôt qu’interprété.

<a id="origin-load"></a>

### Charge de l’origine

- Un démarrage à froid, quelle qu’en soit la raison (premier démarrage, arrêt impropre, instantané échoué ou non fiable, exécution dégradée), change l’époque : chaque fichier de cache existant de l’espace de noms devient inaccessible et chaque requête est un miss à l’origine jusqu’à ce que le cache soit de nouveau chaud. Planifiez les redémarrages en conséquence et attendez-vous à un trafic vers l’origine proportionnel à la taille de l’espace de noms.
- Un espace de noms désactivé transmet chaque requête à l’origine jusqu’au redémarrage de nginx ; le module ne rebascule jamais à l’exécution, si bien qu’un environnement instable ne peut pas faire osciller le cache.
- Une restauration à chaud conserve l’époque et les règles, mais le chargeur de cache natif doit encore reconstruire son propre index en mémoire partagée à partir du disque avant que les hits reprennent. Le module ne modifie ni ne mesure ce passage ; aucune mesure de hits/miss ni d’amplification vers l’origine après redémarrage n’existe pour cette implémentation.
- Un échec de persistance pendant l’arrêt peut retarder l’instantané anticipé de cinq secondes environ avant que l’instantané final s’exécute. Prévoyez la marge correspondante dans le délai d’arrêt ; un kill qui arrive avant qu’un instantané soit terminé laisse le démarrage suivant à froid.

<a id="reading-cache-files"></a>

### Lire les fichiers de cache en mode générations

Un navigateur de cache, un préchargeur ou un rapport d’utilisation ne peut pas déduire la validité d’une génération des seuls fichiers : des fichiers périmés peuvent subsister après une invalidation, même sans remplacement. La ligne `KEY:` d’un fichier de génération est `p4:<namespace>:<epoch>:<generation>:<logical key>`. Le [point d’accès au statut](DIRECTIVES.fr.md#cache_purge_queue_status) expose l’état de l’espace de noms. La génération courante d’une clé est `baseline`, sauf si une règle exacte ou de préfixe l’a augmentée ; ces règles ne figurent pas dans la réponse.

| État de l’espace de noms du fichier | Verdict |
|---|---|
| Espace de noms absent de la liste | `unknown` |
| L’époque du fichier diffère de `epoch` | `stale` |
| L’époque correspond ; la génération du fichier est inférieure à `baseline` | `stale` |
| L’époque correspond ; la génération vaut au moins `baseline` ; `rules` vaut `false` | `live` |
| L’époque correspond ; la génération vaut au moins `baseline` ; `rules` vaut `true` | `unknown` |

Ici, **live** signifie seulement que le fichier n’est pas périmé selon la génération de l’espace de noms ; cela ne prouve ni la fraîcheur du contenu, ni la validité du TTL, ni un HIT du cache NGINX. Avec `namespaces_complete=false`, les entrées renvoyées restent utilisables et les espaces omis sont inconnus.

Un fichier de génération supérieure, avec un même espace de noms, une même époque et une même clé logique, prouve que celui de génération inférieure est périmé : la génération courante ne diminue jamais au sein d’une époque. Sinon, conservez le verdict unknown.

Lisez le statut avant et après le parcours, en associant les entrées par nom d’espace de noms. N’utilisez les verdicts fondés sur le statut d’un espace que s’il figure dans les deux réponses et que `epoch`, `baseline` et `serial` restent identiques. Un état absent ou modifié invalide ses verdicts. Comparez les époques uniquement par égalité. Ces observations n’empêchent pas des invalidations ultérieures.

Une file de nettoyage vide ne prouve pas la validité. Une requête commencée avant l’invalidation peut écrire un fichier de l’ancienne génération après la fin du nettoyage. Le fichier reste jusqu’à un nettoyage ultérieur ou son éviction par le cache natif. De plus, le nettoyage ne vise que le chemin de cache de la location PURGE, alors qu’un espace de noms peut être partagé entre plusieurs chemins.

---

<a id="performance-tuning"></a>

## Réglage des performances

`queue_size` borne le travail inachevé, `batch_size` groupe les tâches par worker et `throttle_ms` espace les lots. Mesurez latence, contention disque et âge de file avant/après réglage. Une capacité accrue n’augmente pas le débit de drainage.

Ces préréglages sont des points de départ, pas des performances matérielles annoncées. Les colonnes omettent le préfixe `cache_purge_`.

| Charge / budget de stockage | `queue_size` | `batch_size` | `throttle_ms` |
|---|---:|---:|---:|
| Hôte ou stockage limité | 512 | 5 | 25ms |
| Base générale | 2048 | 20 | 10ms |
| Stockage rapide avec marge mesurée | 8192 | 50 | 5ms |
| Courtes pointes, drainage prudent | 8192 | 5 | 50ms |

Par exemple, le préréglage général :

```nginx
cache_purge_background_queue on;
cache_purge_queue_size        2048;
cache_purge_batch_size        20;
cache_purge_throttle_ms       10ms;
```

Une grande file absorbe une pointe, mais finit par saturer si les arrivées dépassent durablement les fins. Estimez la marge supplémentaire par `max(0, arrival_rate - completion_rate) * burst_seconds` tâches, avec des taux après déduplication en tâches/s. Prévoyez durées inégales et arriéré existant. Attendre l’admission ajoute requêtes/connexions ouvertes : budgétez mémoire et descripteurs quand le stockage sature.

<a id="memory-sizing"></a>

### Dimensionnement mémoire

La taille configurée découle des structures natives :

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

| Composant | Mémoire réservée ou utilisée |
|---|---|
| Réserve de tâches | `Q * S`, avec arrondi slab et noms clé/pool intégrés |
| Métriques d’un chemin | `R * NGX_MAX_PROCESSES`, plus alignement ; 192 KiB pour pas de 192 octets et 1024 slots |
| Contrôle de file | `H`, dont propriétaires de processus et tableaux d’époques |
| Réserve des chemins | `M`, dont noms, racines rbtree, alignement et métriques |
| Zone minimale | Huit pages natives |

Avec la structure LP64 mesurée (`I=184`, `H=20576`, chemin 104 octets, statistiques 144), ligne de cache 64 octets, pages 4 KiB et un chemin de 20 octets :

| Capacité | Octets de zone | MiB de zone |
|---:|---:|---:|
| 512 | 1654784 | 1.58 |
| 2048 | 5373952 | 5.12 |
| 8192 | 20242432 | 19.30 |

Une tâche occupe `I + index_bytes + 1 + pool_name_bytes` avant arrondi slab. L’index intégré contient un octet d’action puis la clé historique ou le nom d’espace ; `purge_all` historique garde seulement son marqueur. La capacité borne attentes et actives ensemble. Structures natives, ligne de cache, `NGX_MAX_PROCESSES` et chemins déterminent le résultat ; Windows et 32 bits diffèrent. La protection de reload consomme davantage de SHM. L’allocation peut échouer avant la limite de tâches.

La mémoire de processus est distincte. Chaque parcours actif utilise un tampon fixe de clé, un tampon réutilisable de chemin et une frame fixe par répertoire ouvert. Les frames gardent des longueurs sans recopier les ancêtres : `O(depth + longest_path)`, indépendant du nombre de fichiers. Les flux de répertoire ont leurs tampons de plateforme. Les requêtes attendant gardent un petit contexte temporisateur/nettoyage sans curseur. Piles de threads et pools natifs coûtent séparément.

L’espace de noms a sa propre taille SHM. Un scanner REFRESH réserve un tampon/contexte LP64 fixe de 283864 octets (32 entrées), plus frames et au plus 32 sous-requêtes du pool HTTP. Finir une page libère la requête ; continuer en crée une autre. Les attentes supplémentaires n’allouent pas de tableaux de candidats.

<a id="throughput-and-latency"></a>

### Débit et latence

Pour un worker occupé en continu, approximation utile :

```text
B = tasks completed in a batch
T = throttle delay in milliseconds
D = elapsed batch processing time in milliseconds, including slice waits
rate_per_worker ~= 1000 * B / (D + T) tasks/s
```

Omettre `D` donne le plafond de planification `1000 * B / T`, soit 1000 tâches/s par worker par défaut. Ce n’est ni une mesure ni un débit de fichiers supprimés. Dix tâches totalisant 200 ms avec pause de 10 ms donnent environ 47,6 tâches/s. Le stockage est partagé : multiplier par les workers ne garantit pas le débit. Un worker inactif peut attendre `10 * T` plus le retard de boucle avant de rechercher du travail.

Réduisez le lot ou augmentez la pause pour limiter le travail entre repos. Le pool facultatif réduit la latence du worker pendant l’E/S. Aucun réglage ne borne une syscall ni ne découpe une tâche threadée en lots.

---

<a id="monitoring-and-debugging"></a>

## Supervision et débogage

L’[endpoint de statut](DIRECTIVES.fr.md#cache_purge_queue_status) montre attente, activité, admission, doublons, suppressions et HIT/MISS. `202 Accepted` confirme admission/regroupement, pas suppression ni invalidation logique immédiate. Surveillez latence, âge de file et contention de stockage ensemble.

Configurez `cache_purge_traffic_class` dans le contexte `http`. La variable est actualisée en phase log ; les variables upstream non cacheables comme `$upstream_http_*` sont donc lues après réception des en-têtes de réponse. Le détail apparaît dans `responses.by_class` et les valeurs sans correspondance restent dans les totaux. La zone SHM conserve trois emplacements entre les reloads ; un reload demandant un quatrième nom distinct est refusé, limite que `nginx -t` ne vérifie pas. Voir [cache_purge_traffic_class](DIRECTIVES.fr.md#cache_purge_traffic_class).

| Niveau | Condition |
|---|---|
| `warn` | Clé trop longue, pool supprimé ou valeur plafonnée |
| `error` | Accès refusé, recherche cache/profil REFRESH échoué, reprises épuisées ; pool natif ou lecture Windows échouée |
| `crit` | Échec ouverture/stat/suppression ou répertoire ; lecture POSIX native échouée |
| `alert` | Échec de fermeture de fichier ; master et workers de même UID (`same-uid`) ; un marqueur d’époque qui ne peut pas être rendu durable ; aucune époque sûre (cache désactivé) ; un instantané qui ne tient pas dans la zone partagée ; watchdog indisponible |
| `emerg` | Configuration invalide, SHM incompatible, redimensionnement ou allocation de métadonnées au reload en échec ; un masque de signal irrétabliable, suivi de `exit(2)`. Persistance de l’espace de noms : un marqueur dirty qui ne peut pas être créé, synchronisé ou remplacé, ou un marqueur d’époque qui ne peut pas être créé ; une étape de retour arrière qui échoue pendant l’annulation d’un démarrage abandonné ; deux espaces de noms qui résolvent au même répertoire d’état ou utilisent le même inode de verrou ; un reload qui ne trouve aucun état partagé utilisable ou trouve une identité d’espace de noms modifiée |
| `debug` | Contexte supplémentaire de requête et parcours |

Diagnostics de persistance de l’espace de noms (tous avec le préfixe `ngx_cache_purge: ` ; les messages au niveau de l’espace de noms nomment en plus l’espace de noms) :

| Thème du message | Niveau | Signification |
|---|---|---|
| `master and worker processes run as the same user` | `alert` | Exécution sans persistance tant que l’enregistrement de lignée peut être révoqué, `same-uid` ; sinon l’alerte `no safe cache epoch` suit et le cache est désactivé avec la même cause |
| `cannot create state directory`, `cannot open state path`, `must be owned by the user running the nginx master`, `cannot restrict the state directory` | `warn` | Exécution sans persistance, `state-directory` ; corrigez le propriétaire et le mode puis redémarrez |
| `no fork-safe open-file-description lock backend`, `cannot open namespace lock`, `namespace lock file is not a regular file` | `warn` | Exécution sans persistance, `state-lock` |
| `is locked by another live nginx master` | `warn` | Cache désactivé, `lock-contention` ; un second master n’est pas pris en charge |
| `the parent directory of the state path must be owned by the user running the nginx master` | `warn` | Cache désactivé, `parent-directory` |
| `cannot precommit a running restore lease` | `alert` | Cache désactivé, `control-directory` |
| `cannot create a running marker`, `cannot sync the running marker`, `cannot replace` | `emerg` | Le marqueur dirty n’a pas pu être créé ou rendu durable ; le cache de l’espace de noms est désactivé (`state-directory`) et l’alerte `no safe cache epoch` suit |
| `cannot create a new epoch` | `emerg` | Un marqueur d’époque n’a pas pu être créé (erreur d’E/S) ; l’exécution est dégradée (`state-directory`) ou, lorsque l’enregistrement de lignée ne peut pas être révoqué, désactivée |
| `no safe cache epoch can be established` | `alert` | Cache désactivé : `no-entropy` lorsque le CSPRNG du système d’exploitation est indisponible, sinon l’état persisté est inutilisable (un marqueur qui n’a pas pu être rendu durable, un répertoire parent ou de contrôle non fiable, ou un résultat dégradé dont l’enregistrement de lignée n’a pas pu être révoqué) ; redémarrez après avoir corrigé la cause |
| `resolve to the same state directory`, `use the same lock inode` | `emerg` | Deux espaces de noms visent le même répertoire ou le même inode de verrou ; tout le démarrage est abandonné avec un retour arrière |
| `has no shared state`, `has no initialized shared state`, `has no active master persistence registry`, `changes state path`, `has shared state version`, `cache purge namespace zone identity changed` | `emerg` | Un reload n’a trouvé aucun état partagé utilisable ou a trouvé une identité d’espace de noms modifiée ; un redémarrage complet est requis |
| `cannot restore state directory mode during rollback`, `cannot remove new state directory` | `emerg` | Une étape de retour arrière a échoué pendant l’annulation d’un démarrage abandonné ; vérifiez le répertoire d’état avant de redémarrer |
| `refusing to restore the persisted state` | `warn` | Démarrage à froid avec une époque nouvelle ; le message nomme le bail, la lignée ou le contrat de format en échec ainsi que la réinitialisation par l’opérateur |
| `was not shut down cleanly; rotating its epoch` | `warn` | Marqueur dirty trouvé ; démarrage à froid |
| `running non-persistent for this run` | `warn` | Mode dégradé avec le motif ; l’invalidation continue de fonctionner en mémoire, mais plus aucun instantané anticipé ni final n’est écrit pour l’espace de noms et le démarrage suivant est à froid |
| `is draining for a shutdown snapshot; the invalidation is rejected`, `nginx is shutting down; the purge request is rejected` | `warn` | Un PURGE/REFRESH tardif pendant l’arrêt a été rejeté |
| `refusing to publish a clean snapshot because a generation mutation is unfinished` | `error` | Le marqueur dirty est conservé ; le démarrage suivant fait tourner l’époque |
| `the early shutdown snapshot attempt budget is exhausted` | `warn` | L’instantané final réessaie une fois |
| `cannot restore the master signal mask ... exits now` | `emerg` | Le processus se termine avec le statut 2 ; corrigez l’environnement qui a fait échouer `pthread_sigmask` |
| `runs with its cache disabled; the purge request is refused` | `warn` | PURGE/REFRESH a répondu `500 cache_unavailable` |

Les diagnostics utilisent les fonctions natives NGINX et le préfixe `ngx_cache_purge: `. NGINX ajoute niveau, date, IDs processus/thread, texte errno et contexte requête/configuration. Les messages de fichiers nomment l’opération réelle et citent le chemin ; espace de noms et REFRESH indiquent objet et motif du refus. Utilisez un parseur standard du journal NGINX et filtrez le préfixe.

Le débogage utilise `NGX_LOG_DEBUG_HTTP` et exige compilation `--with-debug` et `error_log /var/log/nginx/error.log debug;`.

La pression de file apparaît en métriques d’attente, sans avertissement par reprise. Un fichier disparu est une course attendue, sans diagnostic du module. Les auxiliaires natifs — parseur, allocateur, E/S, pools — gardent leur format ; examinez le journal complet lors d’un échec.

```bash
tail -f /var/log/nginx/error.log | grep 'ngx_cache_purge:'
```

Voir les [contrôles de journalisation](../../t/TESTING.md#logging-contracts) pour les diagnostics testés.

---

<a id="troubleshooting"></a>

## Dépannage

| Symptôme | Vérification ou réglage |
|---|---|
| Latence du worker lors de grands parcours | Activez file et pool facultatif pour E/S. Exact/Vary et file désactivée restent synchrones. |
| Attentes d’admission croissantes | Vérifiez arrivées, âge, pool et disque. Plus de capacité absorbe les pointes ; redimensionner exige redémarrage. |
| iowait élevé | Réduisez `cache_purge_batch_size`, augmentez `cache_purge_throttle_ms`, limitez les purges entrantes. |
| Drainage lent | Mesurez durée et contention avant d’augmenter le lot ou réduire la pause. |
| Le client attend les anciens `412`/`404` | Supprimez `cache_purge_legacy_status` ; traitez `200` avec `Cache-Purge-Code: no_match`. |
| Variantes Vary restantes | Activez `cache_purge_vary_aware` ; vérifiez résultat principal et limite de 511 octets. |
| Travail admis apparemment incomplet | Vérifiez activité, récupération et erreurs. `202` n’est pas un reçu de fin ; une corruption SHM suspectée impose un redémarrage. |
| Le statut affiche `persistence: "degraded"`, `degraded_reason: "same-uid"` | Le master et ses workers partagent un même UID. Exécutez les workers sous un autre utilisateur (`user ...;` sous un master root) et redémarrez ; un reload ne réévalue pas. D’ici là, l’invalidation fonctionne en mémoire et chaque redémarrage est à froid. Ce mode dégradé n’existe que tant que le répertoire parent du répertoire d’état est privé au master ; avec la même cause et `persistence: "disabled"`, l’enregistrement de lignée n’a pas pu être révoqué et le cache est coupé à la place. |
| `degraded_reason: "state-directory"` | Vérifiez que le répertoire d’état existe, est un répertoire, appartient à l’utilisateur du master et n’est pas accessible en écriture au groupe ni aux autres (`chown`, `chmod 0700`), puis redémarrez. |
| `degraded_reason: "state-lock"` | La plateforme n’a pas de backend de verrou OFD, ou `.lock` n’est pas un fichier ordinaire appartenant au master, avec un seul lien et en mode `0600`. La persistance nécessite Linux. |
| `degraded_reason: "watchdog"` | Le watchdog d’arrêt n’a pas pu être créé ou relancé, et l’espace de noms a donc été rétrogradé pour cette exécution. Plus aucun instantané anticipé ni final n’est écrit pour lui : l’enregistrement de lignée est empoisonné, le démarrage suivant est à froid et l’invalidation continue de fonctionner en mémoire. Recherchez dans l’`alert` précédent des erreurs de `pthread_create`, `pthread_atfork` ou de masque de signal. |
| `persistence: "disabled"`, chaque requête est un miss à l’origine | Lisez `degraded_reason` : `no-entropy` (aléa du système d’exploitation), `lock-contention` (un second master vivant), `parent-directory` (corrigez le parent du répertoire d’état), `control-directory` (corrigez `/var/lib/ngx-cache-purge` et son parent), `state-directory` (un marqueur n’a pas pu être rendu durable), ou `same-uid` et `watchdog` : l’exécution devait être dégradée, mais l’enregistrement de lignée n’a pas pu être révoqué parce que le répertoire parent du répertoire d’état n’est pas privé au master ou que l’enregistrement n’a pas pu être écrit, donc le cache a été désactivé à la place. Corrigez la cause et ce répertoire parent, puis redémarrez ; rien ne réactive le cache à l’exécution. |
| Tout est un miss après un redémarrage | Attendu après un démarrage à froid : un arrêt impropre, un instantané échoué ou non fiable, ou une exécution dégradée précédente fait tourner l’époque. Recherchez dans le journal `was not shut down cleanly` ou `refusing to restore`, et dans la réponse de statut un mode dégradé. |
| `committed_serial` est en retard sur `serial` ou `mutation_in_progress: true` dans la réponse de statut | Dans un espace de noms actif (sans champ `persistence`), une mutation est en cours ; les trois champs disparaissent dès qu’elle est validée. S’ils persistent, un worker est mort entre les étapes de la mutation : chaque instantané refuse de se publier propre et le démarrage suivant fait tourner l’époque. Une entrée `degraded` ou `disabled` porte toujours les trois champs, même à ces valeurs saines : leur simple présence ne signifie rien là-bas, seuls `committed_serial` sous `serial` ou `mutation_in_progress: true` signifient quelque chose. |
| L’arrêt final journalise `refusing to publish a clean snapshot because a generation mutation is unfinished` | Le marqueur dirty est conservé et le démarrage suivant fait tourner l’époque ; aucune action n’est nécessaire au-delà de la charge vers l’origine d’un démarrage à froid. `poisoned` n’est verrouillé que par cet instantané final, alors que les workers sont déjà partis, donc une réponse de statut ne peut normalement pas afficher `poisoned: true` ; ne le cherchez pas là. |
| PURGE ou REFRESH n’obtient pas de réponse pendant un arrêt | Attendu : une fois l’instantané anticipé commencé, les invalidations sont rejetées et journalisées. Réessayez après le redémarrage. |
| PURGE ou REFRESH renvoie `500 cache_unavailable` | Le cache de l’espace de noms est désactivé ; voir la ligne `persistence: "disabled"`. |

---

<a id="temporary-directories"></a>

## Répertoires temporaires

Les parcours ignorent les temporaires configurés sous la racine, en comparant des composants complets. Les noms tels que `proxy_temp` ne sont pas réservés sans configuration temporaire. Seuls les fichiers réguliers de nom exactement 32 caractères hexadécimaux sont candidats. Les temporaires numériques ou suffixés sont ignorés, y compris avec `use_temp_path=off`.

Chaque parcours valide version native d’en-tête, offsets, marqueur `KEY: ` complet, CRC32 et hash clé/variante du nom, avec plafond de clé de 8192 octets. Fichiers mal formés, tronqués, d’une autre version ou incohérents sont ignorés même par purge-all. Les longueurs ETag/Vary égales au maximum natif sont acceptées. Valider le format n’authentifie pas un fichier malveillant.

La racine peut être un lien symbolique ou une jonction Windows ; les liens/reparse points descendants sont ignorés. En POSIX avec détection complète des fonctions relatives à un descripteur, les enfants utilisent `ngx_openat_file`/`ngx_file_at_info` natifs avec no-follow ; suppression relative au parent maintenu ouvert. Cela empêche la redirection par remplacement d’un lien descendant, mais pas le déplacement d’un répertoire déjà ouvert. Windows et anciens Unix utilisent chemins complets et vérifications de liens, avec une course de remplacement restante. Recherche/suppression exacte historique utilise aussi les chemins complets. Gardez les racines privées, sans écrivains non fiables.

Écrivez les chemins canoniques de façon cohérente : les comparaisons ne résolvent pas les alias de liens, montages ou Unicode. Les tâches conservent leur protection ; un doublon récent actualise l’attente ou la prochaine répétition. Le passage actif garde l’ancienne ; ce n’est pas l’union de toutes les générations vivantes de workers. Ne réaffectez pas les chemins tant que des tâches concernées attendent ou s’exécutent.

---

<a id="testing"></a>

## Tests

La [carte de couverture](../TEST_COVERAGE.md) (en anglais) distingue les cas testés des lacunes restantes.

Compilez et exécutez la suite complète dans Docker :

```sh
make test-all
NGINX_VERSION=1.31.10 make test-all
```

Depuis `t/`, les services Compose existants restent disponibles :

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

Avec le plugin Compose, utilisez `docker compose` à la place de `docker-compose` ; les Makefiles détectent les deux. `nginx-test` et `make test-all` lancent les sept suites `t/*.t` via le même `prove` qu’en CI. L’image d’intégration inclut contrôles natifs des auxiliaires/structures et exécution en pool. Les compilations strictes sans threads testent l’incrémental. Chaque test échoué fait échouer la commande.

Voir [`t/TESTING.md`](../../t/TESTING.md) pour compilations strictes, sanitizers, Valgrind, plateformes et rapports. Tous les jobs GitHub sont dans `build-test-release.yml`.

<a id="security"></a>

## Sécurité

- Restreignez les points de terminaison PURGE avec les directives `allow` / `deny` ou une couche d'authentification en amont. Ne les exposez jamais publiquement.
- Réglez `cache_purge_queue_size` en fonction du trafic afin de limiter la mémoire partagée consommée lors des pics de requêtes.
- Envisagez d'associer les locations purge à `limit_req` pour limiter les requêtes PURGE indépendamment du trafic normal.
- Mode génération : le répertoire d’état doit appartenir à l’utilisateur qui exécute le master nginx et ne doit pas être accessible en écriture à son groupe ni aux autres, et la persistance exige des utilisateurs master et worker distincts sous Linux. Une violation, un déploiement de même UID, un second master vivant ou un CSPRNG du système d’exploitation manquant dégrade ou désactive l’espace de noms avec un statut et un journal visibles au lieu d’arrêter nginx ; voir le [modèle de confiance](#trust-model) et le [tableau des motifs](DIRECTIVES.fr.md#namespace-degraded-and-disabled-modes). Gardez le chemin de contrôle, le chemin d’état et chaque ancêtre non accessibles en écriture à un attaquant pendant la durée de vie du cache, et [réinitialisez l’état](MIGRATION.fr.md#resetting-and-recovering-namespace-state) après toute violation : le module rejette les chemins actuellement non fiables mais ne peut pas détecter un retour arrière historique.
- Mode génération : chaque sélecteur PURGE distinct peut ajouter des règles et un sélecteur peut mesurer jusqu'à 8096 octets. L'épuisement de `cache_purge_namespace` réinitialise l'espace de noms, invalide toutes ses entrées et renvoie `507`. Limitez les personnes autorisées à envoyer PURGE et REFRESH, et déclenchez une alerte si le compteur `full` de la réponse d'état augmente.

