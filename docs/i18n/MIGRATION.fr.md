# ngx_cache_purge

[README](README.fr.md) · [Directives](DIRECTIVES.fr.md)

<a id="migration"></a>

## Migration

<a id="queue-and-status-changes"></a>

### Évolution de la file et du statut

Les changements de structure SHM nécessitent un redémarrage complet. La syntaxe méthode/ACL et les gestionnaires de protocole sont conservés. v4 utilise JSON par défaut, des codes identiques dans l’en-tête et le corps, et `200 no_match` en l’absence d’entrée. `cache_purge_legacy_status` ne produit qu’un avertissement. Adaptez les clients au [contrat HTTP](../HTTP_RESPONSES.md). La capacité inclut les tâches affectées ; la surcharge attend l’admission. Les doublons actifs peuvent programmer un nouveau passage.

Le statut ajoute des champs sans supprimer les anciens noms. `requests.overflow` compte l’attente d’admission. Les métriques sont approximatives, cumulées sur 64 bits. Avec threads, référencer `default` l’enregistre automatiquement ; un pool nommé isole l’E/S. Une configuration de statut seule alloue SHM.

Générations et REFRESH exigent une activation explicite en v4.0. Liez `cache_purge_key` et utilisez `$cache_purge_key` comme totalité de la clé native dans chaque location participant. Les noms physiques changent ; les anciens fichiers deviennent froids et attendent expiration native ou nettoyage historique explicite. Conservez les marqueurs avec le cache. Les anciens locations PURGE ne gagnent pas REFRESH. Les utilisateurs du PR60 expérimental doivent configurer endpoint/profil et paginer ; réponse illimitée, déduction URI/Host et extension implicite des méthodes de PR60 ne sont pas des garanties de compatibilité.

<a id="enabling-namespace-persistence"></a>

### Activer la persistance de l’espace de noms

Les clés de génération sont un opt-in (voir ci-dessus). Conserver l’époque et les règles d’un espace de noms entre des redémarrages ordonnés est un opt-in supplémentaire, avec des prérequis. Le contrat se trouve dans [exploitation des clés de génération](OPERATIONS.fr.md#the-clean-restart-contract) ; la référence, dans [directives](DIRECTIVES.fr.md#cache_purge_namespace).

1. Exécutez le master et ses workers sous des utilisateurs distincts. Un master root avec `user nobody;` (ou tout autre utilisateur worker) convient. Un master non root, `user root` et nginx rootless ne conviennent pas : une telle exécution ne restaure jamais rien et ne publie jamais d’instantané, et il n’existe aucun opt-in. Elle ne s’exécute sans persistance (`degraded_reason: same-uid`) que tant que l’enregistrement de lignée peut être révoqué, c’est-à-dire tant que le répertoire parent du répertoire d’état appartient au master et n’est pas accessible en écriture au groupe ni aux autres ; sinon son cache est désactivé et les requêtes sont transmises à l’origine avec la même cause. Seul Linux fournit les backends de verrou et de descripteur requis.
2. Préparez le répertoire parent du répertoire d’état. Il doit appartenir à l’utilisateur du master et ne pas être accessible en écriture au groupe ni aux autres, car l’enregistrement de lignée est écrit à côté du répertoire. Pour un master root et le répertoire d’état `/var/lib/nginx/cache-purge` :
   ```sh
   install -d -o root -g root -m 0755 /var/lib/nginx
   ```
   Le master crée lui-même le répertoire d’état avec le mode `0700` lorsqu’il manque. Si une ancienne version l’a laissé appartenant à l’utilisateur worker, rendez-le une fois au master : `chown root /var/lib/nginx/cache-purge && chmod 0700 /var/lib/nginx/cache-purge`. Un volume monté doit présenter au master la même propriété.
3. Préparez l’emplacement du répertoire de contrôle. Le module crée `/var/lib/ngx-cache-purge` avec le mode `0700` à la première utilisation ; son parent (`/var/lib`) doit appartenir à l’utilisateur du master et ne pas être accessible en écriture au groupe ni aux autres, et l’emplacement doit être accessible en écriture au master. Dans un conteneur, assurez-vous qu’il ne s’agit pas d’un montage en lecture seule ou appartenant au worker. Si un bail ne peut pas être publié à cet endroit, le cache de l’espace de noms est désactivé (`control-directory`).
4. Gardez le répertoire en local. Les systèmes de fichiers réseau, ainsi qu’un répertoire d’état partagé entre hôtes ou entre versions différentes du module, sortent de la garantie de confiance.
5. Déclarez l’espace de noms, liez-le avec `cache_purge_key`, utilisez `$cache_purge_key` comme clé de cache native et démarrez nginx. Vérifiez le journal et la réponse de statut : un espace de noms sain n’affiche aucun champ `persistence`. Le premier démarrage est un démarrage à froid par définition, puisqu’aucun instantané n’existe encore.
6. Arrêtez nginx proprement pour que le premier instantané soit validé, puis redémarrez : la réponse de statut conserve la même `epoch` et les entrées intactes sont de nouveau des HIT. Un arrêt impropre, une terminaison avant la fin de l’instantané ou une exécution dégradée fait tourner l’époque au démarrage suivant, et chaque entrée est de nouveau un miss.

Un reload ne réévalue jamais l’environnement : changer l’utilisateur worker ou corriger un répertoire ne prend effet qu’après un redémarrage complet. Changer la taille, le chemin ou le nom de l’espace de noms demande de toute façon un redémarrage complet.

Comportement qui accompagne le binaire avec persistance : PURGE et REFRESH répondent `500 cache_unavailable` tant que le cache d’un espace de noms est désactivé ; les invalidations qui arrivent après le début d’un instantané d’arrêt sont refusées, le client n’obtient aucune réponse de succès et le journal nomme le refus ; et `namespaces[].epoch` dans la réponse de statut est conservé entre des redémarrages propres et fiables au lieu de changer à chaque redémarrage complet. Voir [réponses HTTP](../HTTP_RESPONSES.md).

<a id="resetting-and-recovering-namespace-state"></a>

### Réinitialiser et récupérer l’état de l’espace de noms

Le module ne supprime jamais un instantané ni un enregistrement de lignée, et il ne peut pas détecter un retour arrière complet effectué hors de la frontière supposée. Une réinitialisation est donc une action de l’opérateur avec une frontière définie :

| Action | Effet |
|---|---|
| Supprimer uniquement les fichiers d’état (`<hex(name)>.state`, marqueurs, fichiers d’époque) ou uniquement l’enregistrement de bail | L’ancien instantané n’est jamais restauré : le démarrage suivant est à froid, écrit un instantané et un bail neufs, et les redémarrages à chaud reprennent après sa propre validation propre |
| Supprimer les fichiers d’état et l’enregistrement de bail, ou configurer un chemin d’état réellement neuf | Tout est réinitialisé immédiatement : le démarrage suivant est un démarrage à froid silencieux |
| Réparer uniquement les permissions | Ce n’est pas une récupération. La restauration automatique fait à nouveau confiance à un chemin réparé ; après toute violation, utilisez l’une des lignes ci-dessus |

Utilisez la réinitialisation lorsque le répertoire d’état, son parent, le répertoire de contrôle ou un ancêtre a été accessible en écriture à un attaquant ou à l’utilisateur worker à un moment quelconque ; lorsqu’un worker a été compromis, même si aucun attaquant n’a jamais écrit dans le répertoire d’état, parce que les règles vivent en mémoire partagée et que le prochain arrêt propre rend persistante toute modification faite là par un worker hostile ; lorsqu’un instantané ou un enregistrement de lignée a été remplacé hors du module ; après une exécution dégradée lorsqu’aucun ancien état ne doit rester ; avant de remettre à niveau vers une version avec persistance après avoir exécuté une version sans persistance (voir [Retour arrière](#rolling-back)) ; ou lorsque le journal nomme une restauration refusée et qu’un état propre est préféré à l’attente de la prochaine validation propre.

Un démarrage refusé ou dégradé n’est jamais une raison de vider le répertoire de cache de NGINX : les fichiers de cache portent l’époque dans la clé, de sorte qu’une époque tournée les rend inaccessibles d’elle-même, et ils expirent par le gestionnaire de cache normal.

<a id="binary-upgrade"></a>

### Mise à niveau binaire

Un master qui démarre alors que le précédent est encore vivant trouve le verrou d’état détenu et désactive le cache de chaque espace de noms persistant pendant toute sa vie, avec la cause `lock-contention` : les requêtes sont transmises à l’origine et PURGE et REFRESH répondent `500 cache_unavailable`. Rien ne réactive le cache à l’exécution ; ni un rechargement ni la fin de l’ancien master ne changent cela. Après une mise à niveau binaire (`USR2`), redémarrez complètement nginx pour retrouver le cache. Un master qui ne démarre qu’après la fin du précédent restaure normalement, ce que fait un arrêt puis un démarrage ordonnés.

<a id="rolling-back"></a>

### Retour arrière

Une version sans persistance d’espace de noms laisse le répertoire d’état intact. Si une telle version tourne sur un cache persisté par la version avec persistance et que vous remettez à niveau plus tard, le dernier instantané propre est restauré tel qu’il était. Son époque rend de nouveau accessibles tous les fichiers de cache d’avant le retour arrière, y compris les objets sur lesquels un PURGE a été exécuté pendant que l’autre version tournait, parce que cette version n’a pas pu enregistrer ces PURGE. Réinitialisez l’état avant de remettre à niveau : supprimez les fichiers d’état et l’enregistrement de bail, ou configurez un chemin d’état réellement neuf. Le démarrage suivant est alors un démarrage à froid avec une nouvelle époque.

<a id="from-the-original-frickle-module"></a>

### Depuis le module FRiCKLE original

Les formes méthode/liste d’accès et zone/clé restent disponibles. Les entrées absentes renvoient `200 no_match` ; supprimez `cache_purge_legacy_status` et adaptez les clients. Pour activer l’arrière-plan, ajoutez :

```nginx
http {
    cache_purge_background_queue on;
}
```

<a id="from-nginx-selective-cache-purge-module"></a>

### Depuis nginx-selective-cache-purge-module

Remplacez le module : la file est intégrée. Reportez vos paramètres vers `cache_purge_queue_size`, `cache_purge_batch_size` et `cache_purge_throttle_ms`.
