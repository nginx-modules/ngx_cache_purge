[ngx_cache_purge](README.pt-BR.md)

<a id="directives"></a>

# Diretivas

<a id="proxy_cache_purge"></a>

## `proxy_cache_purge`

```
Syntax:  proxy_cache_purge on | off;
         proxy_cache_purge <method> [purge_all] from all | <cidr> ...;
         proxy_cache_purge <zone> "<key_expression>";
Default: off
Context: http, server, location
```

**Forma no próprio location** (`from …`) — intercepta o método HTTP indicado no location proxy e remove a entrada correspondente. `on` equivale ao método `PURGE`; `off` desativa a limpeza. Restrinja por CIDR ou permita qualquer endereço com `from all`. `purge_all` antes de `from` esvazia a zona inteira independentemente da URI.

**Forma com location separado** (zona e chave) — permitida apenas no location de limpeza, geralmente com captura da chave por regex. Localiza a zona pelo nome e limpa conforme a expressão de chave compilada. É incompatível com `proxy_cache` e `proxy_pass` no mesmo location.

<a id="fastcgi_cache_purge"></a>

## `fastcgi_cache_purge`

```
Syntax:  fastcgi_cache_purge on | off;
         fastcgi_cache_purge <method> [purge_all] from all | <cidr> ...;
         fastcgi_cache_purge <zone> "<key_expression>";
Default: off
Context: http, server, location
```

Equivale a `proxy_cache_purge` para zonas FastCGI configuradas com `fastcgi_cache` / `fastcgi_cache_path`.

<a id="scgi_cache_purge"></a>

## `scgi_cache_purge`

```
Syntax:  scgi_cache_purge on | off;
         scgi_cache_purge <method> [purge_all] from all | <cidr> ...;
         scgi_cache_purge <zone> "<key_expression>";
Default: off
Context: http, server, location
```

Equivale a `proxy_cache_purge` para zonas SCGI configuradas com `scgi_cache` / `scgi_cache_path`.

<a id="uwsgi_cache_purge"></a>

## `uwsgi_cache_purge`

```
Syntax:  uwsgi_cache_purge on | off;
         uwsgi_cache_purge <method> [purge_all] from all | <cidr> ...;
         uwsgi_cache_purge <zone> "<key_expression>";
Default: off
Context: http, server, location
```

Equivale a `proxy_cache_purge` para zonas uWSGI configuradas com `uwsgi_cache` / `uwsgi_cache_path`.

<a id="cache_purge_response_type"></a>

## `cache_purge_response_type`

```
Syntax:  cache_purge_response_type json | html | xml | text | none;
Default: json
Context: http, server, location
```

Seleciona o formato das respostas PURGE bem-sucedidas; JSON é o padrão. `Cache-Purge-Code` corresponde ao código no corpo. As respostas do módulo incluem `Cache-Control: no-store`; erros usam `application/problem+json` conforme a RFC 9457. Chaves textuais recebem escape; chaves binárias usam Base64 com indicação da codificação.

`none` suprime o corpo PURGE: sucesso concluído retorna `204`, trabalho aceito em segundo plano mantém `202` e erros mantêm 4xx/5xx. Status e REFRESH continuam com JSON estruturado. Consulte o [contrato HTTP](../HTTP_RESPONSES.md) para códigos, campos e limites.

<a id="cache_purge_background_queue"></a>

## `cache_purge_background_queue`

```
Syntax:  cache_purge_background_queue on | off;
Default: off
Context: http
```

Ativa processamento adiado de curingas e `purge_all`. Retorna `202 Accepted` após enfileirar ou agregar a uma tarefa idêntica pendente ou ativa. Não altera limpezas de chave exata.

Controla o comportamento legado de curinga/cache inteiro. Uma vinculação `cache_purge_key` sempre usa limpeza física adiada e resposta lógica `200`, mesmo com essa opção desativada.

Fila cheia ou falha de alocação deixa a requisição aberta até conseguir admissão, sem percurso durante a espera. Duplicatas pendentes/ativas podem ser aceitas com a fila cheia. Falha ao alocar o pequeno estado de espera retorna `500`. A limpeza na desconexão cancela o temporizador e libera o contador de espera.

Para esta opção e `cache_purge_vary_aware`, prevalece o último valor declarado. Valores inválidos são rejeitados. `cache_purge_legacy_status` está obsoleto e é ignorado. Threads e ciclo de vida: [modelo de execução](../ARCHITECTURE.md#execution-model).

<a id="cache_purge_queue_size"></a>

## `cache_purge_queue_size`

```
Syntax:  cache_purge_queue_size <number>;
Default: 1024
Minimum: 1
Context: http
```

Máximo de tarefas não concluídas entre todos os caminhos. Pendentes e atribuídas consomem capacidade. Duplicatas compartilham uma alocação; uma repetição mantém a alocação e a vaga. Tarefas distintas aguardam uma vaga livre.

A zona compartilhada é criada ao configurar processamento em segundo plano ou status. Alterar capacidade exige reinício mesmo quando o arredondamento produz o mesmo tamanho. Reload rejeita redimensionamento para preservar trabalho aceito. Adicionar raízes também pode exigir mais memória e reinício. Drene antes as tarefas pendentes/ativas cuja conclusão é necessária.

Declarar um namespace também cria a fila.

O tamanho da zona inclui tarefas, metadados de caminhos e métricas alinhadas dos workers. Depende da compilação e do número de caminhos; veja [dimensionamento de memória](../OPERATIONS.md#memory-sizing).

<a id="cache_purge_thread_pool"></a>

## `cache_purge_thread_pool`

```
Syntax:  cache_purge_thread_pool <name>;
Default: default
Context: http, server, location
```

Seleciona o executor das tarefas aceitas em segundo plano, com herança normal. Exemplo:

```nginx
thread_pool purge_io threads=2 max_queue=128;
http {
    cache_purge_background_queue on;
    cache_purge_thread_pool purge_io;
}
```

NGINX valida os pools nomeados e entrega a conclusão pelo evento nativo da tarefa; não se copiam layouts privados nem filas de conclusão. Com threads, pools personalizados devem existir. Sem threads ou no Windows, a diretiva é aceita e usa etapas limitadas do loop. Pool cheio adia a execução, sem devolver I/O ao loop. Pools dedicados acrescentam pilhas de threads e trocas de contexto.

<a id="cache_purge_batch_size"></a>

## `cache_purge_batch_size`

```
Syntax:  cache_purge_batch_size <number>;
Default: 10
Minimum: 1
Maximum: 64
Context: http
```

Máximo de tarefas por worker entre pausas. O progresso é preservado entre etapas e conclusões de threads. Fila vazia encerra o lote. Valores acima de 64 são limitados com aviso de configuração; zero é rejeitado.

Controla tarefas, não arquivos nem duração do callback. Valores menores acrescentam pausas entre tarefas, mas não interrompem um percurso ativo em thread. Combine com `cache_purge_throttle_ms` ao ajustar a carga de disco.

<a id="cache_purge_throttle_ms"></a>

## `cache_purge_throttle_ms`

```
Syntax:  cache_purge_throttle_ms <time>;
Default: 10ms
Minimum: 1ms
Context: http
```

Pausa entre lotes. Aceita `10ms`, `500ms`, `1s` e valores compostos entre aspas, como `"2s 500ms"`. Inteiros sem unidade são milissegundos: `10` equivale a `10ms`. Sem unidade há aviso de configuração; uma unidade explícita o evita.

Um worker ocioso verifica novamente após dez vezes esse intervalo. Etapas incompletas e mutex ocupado usam temporizadores de 1 ms. São intervalos mínimos de agendamento, não prazos garantidos. Zero e valores além do intervalo seguro de temporizadores da plataforma são rejeitados.

Admissão, pressão no pool e novas tentativas adiadas usam polling de 10 ms.

<a id="cache_purge_queue_status"></a>

## `cache_purge_queue_status`

```
Syntax:  cache_purge_queue_status <cache_path>;
Default: not configured
Context: location
```

Fornece snapshot JSON GET/HEAD com `Cache-Control: no-store`. O caminho deve identificar uma raiz configurada; caminhos desconhecidos impedem carregar a configuração, mesmo com execução em segundo plano desativada. Restrinja o acesso:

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

`queue` descreve a fila compartilhada de todos os caminhos:

| Campo | Tipo / unidade | Significado |
|---|---|---|
| `size` | Inteiro / tarefas | Tarefas aguardando worker |
| `running` | Inteiro / tarefas | Tarefas atribuídas, inclusive aguardando pool |
| `max_size` | Inteiro / tarefas | Capacidade conjunta de pendentes e atribuídas |
| `wait_time` | Inteiro / milissegundos | Idade da pendência mais antiga; zero se vazia |
| `full` | Booleano | A amostra de pendentes mais atribuídas atingiu a capacidade |

`cache` descreve a raiz selecionada pelo location:

| Campo | Tipo / unidade | Significado |
|---|---|---|
| `pending.total` | Inteiro / tarefas | Pendências deste cache |
| `pending.full` | Inteiro / tarefas | Tarefas `purge_all` pendentes, incluídas em `pending.total` |
| `active` | Inteiro / tarefas | Atribuídas até concluir a contabilização |
| `requests.overflow` | Inteiro / requisições | Requisições que esperaram admissão, inclusive por bloqueio/alocação |
| `requests.deduplicated` | Inteiro / requisições | Requisições agregadas a trabalho pendente ou ativo |
| `requests.waiting` | Inteiro / requisições | Esperas atuais de admissão para este cache |
| `files.deleted` | Inteiro / arquivos | Remoções em segundo plano bem-sucedidas informadas ao fim da passagem |
| `files.errors` | Inteiro / erros | Falhas de remoção, exceto arquivo já ausente |
| `files.bytes` | Inteiro / bytes | Tamanho lógico estimado dos arquivos removidos |
| `responses.hit`, `responses.miss` | Inteiro / requisições principais | Decisões HIT/MISS do núcleo observadas na fase de log |
| `responses.hit_ratio` | Número / 0..1 | HIT / (HIT + MISS), ou zero sem observações |
| `responses.by_class.<name>.hit`, `.miss` | Inteiro / requisições principais | Decisões HIT/MISS das requisições classificadas como `<name>`; subconjunto dos totais |
| `responses.by_class.<name>.hit_ratio` | Número / 0..1 | HIT / (HIT + MISS) dessa classe, ou zero sem observações |
| `logical.invalidations` | Inteiro / decisões | Invalidações de geração publicadas, inclusive duplicatas e REFRESH |
| `cleanup.scan_errors` | Inteiro / erros | Falhas de metadados/abertura/leitura/fechamento/alocação em segundo plano |
| `cleanup.retries` | Inteiro / passagens | Passagens adicionais agendadas após falha de limpeza |
| `cleanup.exhausted` | Inteiro / tarefas | Tarefas retiradas após três novas tentativas malsucedidas |

`namespaces` apresenta as entradas `cache_purge_namespace` configuradas, independentemente do cache selecionado por esta location: todos os caminhos de cache de um namespace compartilham seu estado de gerações. Cada entrada é copiada sob o bloqueio do próprio namespace. As entradas são obtidas separadamente; a lista não é um snapshot global.

| Campo | Tipo / unidade | Significado |
|---|---|---|
| `name` | String | Nome do namespace no prefixo da chave de cache `p4:<name>:` |
| `epoch` | String / 10 dígitos | Época do estado atual do namespace; mantida após um reinício limpo e confiável e rotacionada caso contrário |
| `baseline` | String / 16 dígitos hexadecimais em minúsculas | Geração das chaves que nenhuma regra elevou; uma invalidação de todo o namespace a define como `serial` |
| `serial` | String / 16 dígitos hexadecimais em minúsculas | Número de sequência que começa em 1 e avança a cada invalidação publicada nesta época |
| `committed_serial` | String / 16 dígitos hexadecimais em minúsculas | Em um namespace ativo, presente apenas enquanto a evidência está "alta"; em uma entrada degradada ou desativada, sempre presente (veja abaixo): número de sequência da última invalidação totalmente confirmada; um snapshot se recusa a ser publicado limpo enquanto este valor estiver atrás de `serial` ou houver uma mutação em andamento, de modo que uma mutação interrompida nunca fica atrás de um lease limpo |
| `mutation_in_progress` | Booleano | Em um namespace ativo, presente apenas enquanto a evidência está "alta"; em uma entrada degradada ou desativada, sempre presente (veja abaixo): `true` enquanto uma invalidação está entre seus passos de mutação duráveis; o namespace continua servindo, mas nenhum snapshot pode ser publicado limpo até a mutação ser confirmada |
| `poisoned` | Booleano | Em um namespace ativo, presente apenas enquanto a evidência está "alta"; em uma entrada degradada ou desativada, sempre presente (veja abaixo): `true` assim que o snapshot final de desligamento observou uma mutação inacabada (um mutador morto): todo snapshot desta execução se recusa a ser publicado limpo e o próximo início rotaciona em vez de restaurar |
| `full` | Inteiro / eventos | Falhas de alocação de regras que redefiniram este namespace; diferente de zero significa que `cache_purge_namespace` foi esgotado |
| `rules` | Booleano | `true` enquanto uma invalidação exata ou por prefixo está ativa, até a próxima invalidação de todo o namespace (a pressão de memória compartilhada também pode ampliar uma invalidação para todo o namespace) |
| `persistence` | String | Presente apenas quando a execução não é totalmente persistente: `degraded` executa sem persistência (época em memória), `disabled` executa com o cache desligado e encaminha cada requisição à origem |
| `degraded_reason` | String | Presente com `persistence`: `same-uid` (master e workers compartilham um UID; sem persistência apenas enquanto o registro de linhagem puder ser revogado, caso contrário o cache está desligado), `state-directory` (o diretório de estado, um marcador dirty ou um marcador de época não puderam ser criados, verificados ou comprovados duráveis), `state-lock` (sem backend de bloqueio OFD, ou o arquivo de bloqueio não é um arquivo regular confiável), `lock-contention` (outro master vivo mantém o bloqueio; o cache está desligado), `snapshot-io` (uma alocação de memória falhou enquanto um snapshot que havia passado nas verificações de lease e linhagem era analisado em memória), `no-entropy` (o CSPRNG do sistema operacional estava indisponível; o cache está desligado), `watchdog` (o watchdog de desligamento não pôde ser criado ou reiniciado; nenhum snapshot é gravado nesta execução), `parent-directory` (o diretório pai do registro de linhagem não é privado do master; o cache está desligado), `control-directory` (um lease de restauração em execução não pôde ser publicado no diretório de controle; o cache está desligado). Veja [modos degradado e desativado](#namespace-degraded-and-disabled-modes) |

Os três campos de evidência de mutação só são omitidos por um namespace ativo enquanto apenas repetiriam o padrão saudável (um namespace totalmente confirmado); aparecem assim que um deles é `true`, há uma mutação em andamento ou `committed_serial` está atrás de `serial`. Toda entrada `degraded` ou `disabled` traz os três, junto com `persistence` e `degraded_reason`, mesmo em seus valores saudáveis; a simples presença deles não significa nada em uma entrada assim. `baseline` e `serial` têm a mesma largura fixa da geração na chave de cache e podem ser comparados como strings. `namespaces_complete` é `false` quando a lista é truncada para caber na resposta. As entradas retornadas continuam utilizáveis; um namespace ausente é desconhecido. Veja [leitura de arquivos de cache no modo de gerações](OPERATIONS.pt-BR.md#reading-cache-files).

`pending.full` conta operações de cache inteiro; um curinga cuja chave é `*` constitui outro tipo. `active` inclui espera por pool, excluída de `queue.size` e `pending.total`, mas que ocupa capacidade de admissão.

Em varreduras agregadas de namespace, `pending.full` reflete a classificação da primeira tarefa aceita. Scans/probes REFRESH não entram na profundidade da fila PURGE nem nos erros de remoção. Reposicionar uma tentativa adiada pode fazer `wait_time` refletir a idade da cabeça amostrada, não a maior idade pendente.

Cada slot de processo tem um escritor no loop de eventos; início e espaçamento são alinhados à linha de cache. Threads retornam resultados em eventos de conclusão. O leitor de status não usa mutex da fila nem atomic fetch-add, mesmo com incremento zero. Em 64 bits, usa leituras/escritas volatile alinhadas comuns; em 32 bits, verificações de sequência limitadas protegem leituras de 64 bits, podendo omitir um segmento ocupado da amostra. Os campos são aproximados, não uma transação entre workers. Admissão usa estado de controle bloqueado, nunca métricas.

Contadores acumulados saturam no máximo unsigned de 64 bits, persistem em reloads e zeram no reinício. O contador de espera acompanha a limpeza de requisições. Operações síncronas e remoções pelo cache manager não entram nos totais de segundo plano. Bytes estimam comprimentos, não blocos nem espaço efetivamente liberado; leitores abertos e gravações concorrentes alteram o resultado. Resultados parciais contam; resultados de workers que falharam podem faltar. Não são logs de auditoria.

HIT/MISS conta apenas requisições principais com decisão nativa de cache. Ausência de upstream, status zero, BYPASS, EXPIRED, STALE, UPDATING e REVALIDATED são excluídos da razão. Requisições normalmente não cacheadas não viram MISS. Só o monitoramento pode criar SHM com limpeza em segundo plano desligada. Em 32 bits, a idade da fila cobre menos de aproximadamente 24,9 dias; diferença de relógio com sinal negativa vira zero.

## `cache_purge_traffic_class`

```
Syntax:  cache_purge_traffic_class $variable name [name [name]];
Default: not configured
Context: http
```

Divide os contadores `responses.hit` e `responses.miss` por classe de tráfego. A variável é atualizada e lida na fase log para cada requisição principal contabilizada; assim, variáveis upstream não cacheáveis como `$upstream_http_*` são avaliadas após o recebimento dos cabeçalhos da resposta. A classificação pode usar `map`, `geo`, um cabeçalho ou o endereço do cliente.

Valores sem correspondência entram apenas nos totais. Portanto, os contadores por classe são subconjuntos de `responses.hit` e `responses.miss`. A correspondência é exata e diferencia maiúsculas de minúsculas; somente requisições principais com decisão nativa HIT ou MISS são contadas.

O primeiro parâmetro deve ser uma única variável (`$variable` ou `${variable}`). Os nomes devem ter de 1 a 32 caracteres, ser únicos e usar somente letras, números, `_` e `-`. A diretiva pode aparecer uma vez e aceitar no máximo três nomes. A ausência de uma location `cache_purge_queue_status` gera um aviso.

A zona de memória compartilhada mantém três slots de classe durante os reloads. Reordenar ou remover um nome não transfere seus contadores. Um reload que precise de um quarto nome distinto será recusado; `nginx -t` não detecta esse limite. Um reinício completo do NGINX libera os slots.
<a id="cache_purge_legacy_status"></a>

## `cache_purge_legacy_status`

```
Syntax:  cache_purge_legacy_status on | off;
Default: — (obsolete; ignored)
Context: http
```

Diretiva obsoleta, aceita apenas para migração da configuração. Ambos os valores geram um aviso e são ignorados; remova a diretiva. Valores inválidos são rejeitados. Ausência de correspondência síncrona retorna `200 no_match`; limpeza física aceita, `202 accepted`; invalidação de geração publicada, `200 invalidated`. A alternância entre `412` e `404` foi removida. Consulte o [contrato HTTP](../HTTP_RESPONSES.md).

<a id="cache_purge_vary_aware"></a>

## `cache_purge_vary_aware`

```
Syntax:  cache_purge_vary_aware on | off;
Default: off
Context: http
```

Com `on`, após remover o arquivo principal numa limpeza exata bem-sucedida, percorre o cache e remove arquivos restantes com a mesma string `KEY:`. Inclui variantes `Vary` e `gzip_vary` em caminhos distintos com uma chave lógica comum. Verifica `\n` imediatamente após a chave para impedir correspondências falsas de prefixo.

Desativado por padrão porque cada purge exato acrescenta uma varredura completa. Ative para múltiplas representações `Vary`/`gzip_vary`. A varredura também ocorre quando a entrada principal já está ausente. Curingas e `purge_all` já abrangem variantes. Chaves Vary exatas diferenciam maiúsculas e são limitadas a 511 bytes; chaves maiores retornam `400 invalid_selector` antes de qualquer exclusão.

A invalidação por gerações cobre todas as representações da chave lógica sem esta opção.

<a id="cache_purge_namespace"></a>

## `cache_purge_namespace`

```text
Syntax:  cache_purge_namespace <name> <size> <state-directory>;
Default: none
Context: http
```

Agrupa chaves lógicas que compartilham regras de invalidação. Declare o namespace antes de usá-lo em `cache_purge_key`. Seu nome deve conter 1–32 letras ASCII, dígitos, `_` ou `-`. O tamanho da memória compartilhada deve ser de pelo menos oito páginas de memória; esta alocação é separada da fila de limpeza, e declarar um namespace também cria a fila de tarefas. Cada namespace deve usar um diretório de estado distinto: uma grafia duplicada é rejeitada em tempo de configuração, e dois namespaces que resolvem para o mesmo diretório (por um link simbólico ou um bind mount) abortam a inicialização com um rollback. Mudar o tamanho, o caminho ou o nome, ou adicionar ou remover um namespace, exige um reinício completo; um reload que tenta isso é recusado e a configuração antiga continua servindo.

O diretório de estado preserva a época e as regras do namespace entre reinícios. Só é usado enquanto o master pode confiar nele; veja [requisitos de confiança](#namespace-trust-requirements) e [modos degradado e desativado](#namespace-degraded-and-disabled-modes). O contrato de reinício em si está descrito em [operações](OPERATIONS.pt-BR.md#the-clean-restart-contract).

<a id="namespace-state-directory-layout"></a>

### Disposição do diretório de estado

O caminho é normalizado em tempo de configuração: separadores repetidos são unidos, o separador final é removido e componentes `.` ou `..` são rejeitados, de modo que o registro de linhagem é sempre um irmão verdadeiro do diretório. No POSIX o master cria o diretório com modo `0700` quando falta e nunca o registra nos caminhos que o NGINX entrega ao usuário worker. No Windows ele é criado pelos caminhos do NGINX.

| Arquivo | Dono e modo | Finalidade |
|---|---|---|
| `<state-directory>/` | master, `0700` | Diretório; cada arquivo dentro dele é alcançado em relação ao descritor que o master verificou na inicialização |
| `<state-directory>/<hex(name)>.state` | master, `0600` | Snapshot da época, dos contadores e das regras; o nome é o nome do namespace codificado em hexadecimal |
| `<state-directory>/<hex(name)>.running` | master, `0600` | Marcador dirty: presente enquanto uma execução está ativa ou não terminou de forma limpa |
| `<state-directory>/<10 dígitos decimais>` | master, `0600` | Marcador de época; criado com `O_EXCL` e sincronizado com fsync antes de uma nova época ser usada |
| `<state-directory>/.lock` | master, `0600` | Bloqueio de escrita Linux open-file-description mantido pelo master vivo |
| `<state-directory>.p4-lineage` | master, `0600` | Registro de linhagem do lado confiável no diretório pai |
| `/var/lib/ngx-cache-purge/<sha1-hex do caminho de estado>.lease` | master, `0600` | Lease de restauração pré-confirmado no diretório de controle do módulo |

Os dois arquivos fora do diretório de estado não são alcançados por esse descritor. O registro de linhagem é aberto pelo seu caminho absoluto, mas somente depois que o diretório pai do diretório de estado passou na verificação de privacidade do master, com `O_NOFOLLOW`, e é conferido com `fstat` (um arquivo regular do master, com um único link, sem permissões para grupo ou outros e com o tamanho exato do registro). O lease é protegido do mesmo modo depois que o diretório de controle passou na sua verificação de confiança.

O diretório de controle `/var/lib/ngx-cache-purge` é criado com modo `0700` no primeiro uso, é independente do diretório de estado e deve ficar no host local do master. Mantenha o diretório de estado fora dos diretórios de cache e temporários e preserve-o enquanto o cache puder existir. Preserve em particular os marcadores de época: são eles que impedem que um cold start posterior sorteie uma época que arquivos antigos de cache ainda carregam.

<a id="namespace-trust-requirements"></a>

### Requisitos de confiança

A confiança é decidida pelos privilégios reais na inicialização, nunca por um rótulo como "rootless":

- **Usuários diferentes.** O master e seus workers devem executar como usuários diferentes. Um master que não é root não pode trocar de usuário, então seus workers sempre compartilham seu UID; um master root com `user root` também compartilha. Em uma implantação com o mesmo UID um worker pode forjar o snapshot, os marcadores de época e suas somas de verificação, então o namespace nunca restaura nem publica um snapshot. Ele executa sem persistência (uma nova época aleatória em memória, invalidação mantida em memória, nenhum estado restaurável é gravado) apenas enquanto o registro de linhagem confiável puder ser revogado, isto é, enquanto o diretório pai do diretório de estado for privado do master; caso contrário o cache é desativado e as requisições passam direto. A causa é `same-uid` nos dois casos, com `persistence: "degraded"` ou `"disabled"`. Não existe opt-in.
- **Diretório de estado.** Pertence ao usuário que executa o master e não pode ser gravado pelo grupo nem por outros. O master o abre sem seguir um link simbólico, registra dispositivo e inode e ancora a esse descritor cada operação posterior sobre seus arquivos; os demais bits de permissão são restringidos a `0700`. Uma violação degrada o namespace (`state-directory`); corrija dono e modo e reinicie. Devolva uma única vez ao usuário do master qualquer diretório que uma versão anterior tenha deixado pertencendo ao usuário worker, por exemplo `chown <master-user> <state-directory> && chmod 0700 <state-directory>`. Volumes montados que remapeiam donos precisam da mesma propriedade como vista pelo master.
- **Diretório pai.** O diretório pai do diretório de estado contém o registro de linhagem e deve pertencer ao master e não pode ser gravado pelo grupo nem por outros. Caso contrário a restauração automática nunca pode ser revogada, e o cache do namespace é desativado (`parent-directory`) em vez de servir um estado em que não se pode confiar.
- **Diretório de controle.** `/var/lib/ngx-cache-purge` e seu diretório pai devem pertencer ao master e não podem ser gravados pelo grupo nem por outros. A execução deve publicar ali um lease RUNNING antes de aceitar sua primeira mutação; se não puder, o cache é desativado (`control-directory`).
- **Arquivo de bloqueio.** `.lock` deve ser um arquivo regular pertencente ao master, sem hard links e sem permissões para grupo ou outros; qualquer outra coisa degrada o namespace (`state-lock`).
- **Antecessores.** O caminho de controle, o caminho de estado, seus pais e cada ancestral relevante devem permanecer não graváveis por um atacante durante toda a vida do cache. Um worker comum totalmente comprometido não deve obter nenhum caminho para gravá-los.
- **Regras na memória compartilhada.** A época, os contadores de geração e a trie de regras vivem na memória compartilhada, na qual qualquer worker pode gravar. O master as grava no snapshot como estão no desligamento e não consegue distinguir um PURGE legítimo de uma alteração feita por um worker comprometido, de modo que os requisitos acima protegem os arquivos persistentes, não o seu conteúdo. Redefina o estado após qualquer comprometimento de um worker (veja o [guia de migração](MIGRATION.pt-BR.md#resetting-and-recovering-namespace-state)); caso contrário o próximo desligamento limpo torna persistente tudo o que o worker alterou ali, e a próxima inicialização o restaura como confiável.

O código rejeita caminhos atualmente não confiáveis e serve degradado ou desativado. Não detecta um rollback histórico: um par snapshot-registro reescrito por um atacante equivalente ao master, ou um estado completo revertido fora do limite assumido, não é percebido, e a restauração automática volta a confiar em um caminho assim que suas permissões parecem corretas. Reparar permissões, portanto, não é um procedimento de recuperação; após qualquer violação desse tipo, redefina o estado ou configure um caminho de estado realmente novo (veja o [guia de migração](MIGRATION.pt-BR.md#resetting-and-recovering-namespace-state)). Uma âncora de confiança não reversível está fora do escopo deste módulo.

<a id="namespace-degraded-and-disabled-modes"></a>

### Modos degradado e desativado

Problemas de persistência nunca param o NGINX, com uma única exceção estreita que não é um problema de persistência: quando a máscara de sinais do master não pode ser restaurada depois que os sinais foram bloqueados para o watchdog, o processo registra `[emerg]` e sai com status 2 (veja [operação](OPERATIONS.pt-BR.md#shutdown-early-and-final-snapshots)). Cada namespace informa seu modo na [resposta de status](#cache_purge_queue_status): um namespace saudável não mostra nenhum dos campos; caso contrário `persistence` é `degraded` ou `disabled` e `degraded_reason` nomeia a causa.

| `degraded_reason` | Gatilho | Efeito |
|---|---|---|
| `same-uid` | Master e workers compartilham um UID | Nunca restaura nem publica um snapshot; sem persistência com uma época nova em memória enquanto o registro de linhagem puder ser revogado, caso contrário cache desativado com a mesma causa |
| `state-directory` | O diretório de estado não pode ser criado ou aberto, não é um diretório, ou dono ou modo estão errados; ou um marcador dirty ou de época não pôde ser criado ou comprovado durável | Sem persistência; cache desativado quando um marcador não pôde ser comprovado durável |
| `state-lock` | Sem backend de bloqueio OFD nesta plataforma, ou o arquivo de bloqueio não é um arquivo regular confiável de link único do master | Sem persistência. Um binário para Windows nunca informa esta causa: sua verificação prévia e seu passo de bloqueio são compilados fora, e o namespace é informado como ativo sem nunca restaurar nada (veja [escopo de plataforma](OPERATIONS.pt-BR.md#trust-model)) |
| `lock-contention` | Outro master vivo mantém o bloqueio de estado (atualização binária, segundo contêiner) | Cache desativado pelo restante da vida desse master; requisições passam direto; apenas uma reinicialização completa o reativa (veja o [guia de migração](MIGRATION.pt-BR.md#binary-upgrade)) |
| `no-entropy` | O CSPRNG do sistema operacional não forneceu aleatoriedade | Cache desativado; requisições passam direto |
| `parent-directory` | O diretório pai do diretório de estado não é privado do master | Cache desativado; requisições passam direto; um marcador dirty é deixado para que um conserto posterior de permissões não restaure o snapshot antigo |
| `control-directory` | Um lease RUNNING não pôde ser publicado no diretório de controle | Cache desativado; requisições passam direto |
| `snapshot-io` | Uma alocação de memória falhou enquanto um snapshot que havia passado nas verificações de lease e linhagem era analisado em memória | Sem persistência. Um snapshot que não passa em uma verificação de link, dono, modo, tamanho, formato ou soma de verificação é recusado em vez disso com um `[warn]` e um cold start, e nunca produz esta causa; nenhum teste a cobre |
| `watchdog` | O watchdog de desligamento não pôde ser criado ou reiniciado | Sem persistência: nenhum snapshot antecipado nem final é gravado e o próximo início é um cold start; em vez disso cache desativado quando o registro de linhagem não puder ser revogado |

Cada resultado `degraded`, na inicialização ou por um rebaixamento em tempo de execução, passa pelo mesmo passo de revogação antes que o namespace sirva: a execução envenena o registro de linhagem e, quando não consegue — o diretório pai do diretório de estado não é privado do master, ou o registro não pode ser gravado —, o cache é desativado em vez disso e a causa é mantida. `same-uid`, `watchdog` e qualquer outra causa degradada podem portanto também aparecer com `persistence: "disabled"`. No modo `degraded` o namespace serve e invalida a partir da memória: PURGE e REFRESH continuam funcionando, nenhum snapshot é gravado e o próximo início é um cold start. No modo `disabled` o cache do namespace é desligado: o módulo adiciona `$cache_purge_namespace_bypass` a `proxy_cache_bypass` e `proxy_cache_no_cache` (e aos equivalentes FastCGI, SCGI e uWSGI) de cada location que vincula um namespace a um cache; o valor é `1` apenas enquanto o namespace está desativado, e cada requisição passa então direto para a origem sem ler nem gravar entradas de cache. PURGE e REFRESH respondem `500 cache_unavailable`. A origem vê cada requisição até o nginx ser reiniciado. Um modo decidido na inicialização permanece por toda a execução, inclusive entre reloads: um reload nunca reavalia o ambiente, então um namespace com o mesmo UID, com diretório não confiável ou sem entropia mantém seu modo, sua causa e sua época em memória e não retoma gravações de snapshot nem o cache até que um reinício completo decida de novo.

<a id="namespace-restore-rotation-and-reset"></a>

### Restauração, rotação e redefinição

Na inicialização o master restaura `<hex(name)>.state` apenas se todas estas condições valerem: não existe marcador dirty; um lease CLEAN do diretório de controle nomeia exatamente este caminho de estado, esta época, este serial e esta baseline; o diretório pai é privado do master; o snapshot e o registro de linhagem são arquivos regulares de link único pertencentes ao master, sem permissões para grupo ou outros; o digest SHA-1 do registro sobre o snapshot completo e seus campos de cabeçalho corresponde; e o snapshot passa pela validação completa de formato em um modelo temporário privado antes que qualquer estado compartilhado seja tocado. Qualquer violação — mesmo com a CRC32 recalculada — é recusada em voz alta com o contrato nomeado, inicia a frio com uma época nova e nunca restaura parcialmente. Caso contrário o namespace inicia a frio, continua servindo e registra um `[warn]` que nomeia a recuperação pelo operador. Um marcador dirty significa que a execução anterior não confirmou: a época rotaciona para que cada entrada de cache existente fique inalcançável, e entradas invalidadas permanecem inalcançáveis. Quando ambos os candidatos de época exclusivos colidem com marcadores pré-existentes, o cache é desativado em vez de armazenar em cache sob uma época em conflito.

O snapshot detecta corrupção com uma CRC32, mas não detecta falsificação; o SHA-1 do registro de linhagem vincula o snapshot completo, de modo que um corpo substituído não passa enquanto o registro permanece confiável. Nenhum dos dois é autenticação contra um escritor com o mesmo UID: essa implantação nunca persiste, e um atacante equivalente ao master está fora do limite. Uma execução degradada revoga a restauração automática antes de servir envenenando o registro de linhagem (um registro que nunca autoriza restauração); se não puder, o cache é desativado. O módulo nunca exclui o snapshot nem o registro de linhagem.

O limite de redefinição é uniforme: excluir apenas os arquivos de estado ou apenas o lease nunca restaura o snapshot antigo (a execução recusada inicia a frio e os reinícios a quente retomam após sua própria confirmação limpa); excluir os arquivos de estado e o registro de lease, ou configurar um caminho de estado realmente novo, redefine tudo imediatamente. O procedimento está no [guia de migração](MIGRATION.pt-BR.md#resetting-and-recovering-namespace-state).

### Desligamento

O contrato de reinício está documentado em [operações](OPERATIONS.pt-BR.md#the-clean-restart-contract): um snapshot antecipado limitado e de melhor esforço em um master em primeiro plano ou em modo de processo único, um snapshot final na saída do master e nenhuma promessa para um SIGKILL arbitrário. `nginx -t` e `nginx -T` apenas validam a configuração: não bloqueiam, restauram, rotacionam, criam nem removem nenhum estado e não iniciam o watchdog.

Um snapshot cujas regras não cabem na zona compartilhada configurada mantém o namespace persistente, rotaciona a época para invalidar cada entrada de cache existente e registra um `[alert]`; aumente `cache_purge_namespace` e reinicie o nginx. Uma falha de alocação de regras em tempo de execução redefine o namespace e retorna `507 namespace_full` (`refresh_namespace_full` para REFRESH).

<a id="cache_purge_key"></a>

## `cache_purge_key`

```text
Syntax:  cache_purge_key <namespace> "<logical-key-expression>";
Default: none; inherited when configured
Context: http, server, location
```

Vincula o location a um namespace existente e expõe `$cache_purge_key`. Use essa variável como chave inteira em `proxy_cache_key`, `fastcgi_cache_key`, `scgi_cache_key` ou `uwsgi_cache_key`, inclusive no location PURGE separado correspondente. Se a chave nativa expandida divergir da gerada, PURGE retorna `500` em vez de afirmar invalidação estrita. Não referencie `$cache_purge_key` em sua própria expressão lógica. O limite lógico é 8096 bytes. Um PURGE cuja expressão se expande para uma string vazia (por exemplo, `"$arg_v"` sem o argumento) é rejeitado com `400 empty_selector`; somente `*` e `purge_all` selecionam todo o namespace. Além disso, todas as requisições com expressão vazia compartilham uma única entrada de cache; inclua na expressão uma parte não vazia, como a URI. Vincule somente locations participantes quando os demais precisarem da semântica legada; não existe forma `off` para cancelar uma vinculação herdada.

<a id="proxy_cache_refresh"></a>

## `proxy_cache_refresh`

```text
Syntax:  proxy_cache_refresh <zone> "<native-key-expression>";
Default: off
Context: location
```

Cria endpoint REFRESH explícito, exclusivo de requisições principais; outros métodos retornam `405`. Exige vinculação `cache_purge_key`, `$cache_purge_key` como expressão nativa e perfil refresh. A chave lógica expandida seleciona chave exata, prefixo com `*` final ou `*` para o namespace nesse caminho. Proteja o location com acesso/autenticação do núcleo. REFRESH suporta apenas caches proxy; PURGE continua disponível nos quatro protocolos.

<a id="cache_purge_refresh_profile"></a>

## `cache_purge_refresh_profile`

```text
Syntax:  cache_purge_refresh_profile <internal-uri> <logical-key-prefix>;
Default: none
Context: location
```

Mapeia uma representação conhecida para um location proxy interno literal. Remover o prefixo exato e sensível a maiúsculas/minúsculas da chave deve deixar URI de origem iniciada por `/`, preservando query string e escapes. O módulo não adivinha host nem procura `://` na chave. O destino exige `internal`, cache desligado, encaminhamento de cabeçalhos/corpo desligado, método HEAD, Host literal não vazio e cabeçalhos literais de representação. Os dois cabeçalhos condicionais devem usar exatamente `$cache_purge_refresh_etag` e `$cache_purge_refresh_last_modified`; `$cache_purge_refresh_uri` fornece a URI para `proxy_pass`. Essas três variáveis puras só fazem sentido nos probes. O destino é validado em preaccess, inclusive após redirecionamentos internos. O administrador deve garantir a mesma representação de origem identificada pela chave; entradas Vary são ignoradas porque os metadados nativos não guardam os cabeçalhos originais.

Defina `proxy_intercept_errors off` no location do probe. Interceptação herdada é rejeitada para impedir que um erro de origem se torne sucesso invalidante.

<a id="cache_purge_refresh_timeout"></a>

## `cache_purge_refresh_timeout`

```text
Syntax:  cache_purge_refresh_timeout <time>;
Default: 10s
Context: http, server, location
Range:   1ms .. 1h
```

Limita o despacho de novos scans/probes da página REFRESH, incluindo espera pelo scanner do worker. Ao expirar, para novos trabalhos e marca a resposta incompleta. Um HEAD ativo termina segundo `proxy_connect_timeout`, `proxy_send_timeout` e `proxy_read_timeout` do núcleo: configure-os explicitamente. Não é prazo rígido de resposta nem interrompe chamadas de sistema. Desconexão e encerramento gracioso impedem novos despachos, preservando memória de threads ativas até a conclusão nativa.

<a id="cache_purge_refresh_batch"></a>

## `cache_purge_refresh_batch`

```text
Syntax:  cache_purge_refresh_batch <number>;
Default: 32
Context: http, server, location
Range:   1 .. 256
```

Define quantas entradas correspondentes uma página REFRESH coleta antes de responder. A página sempre inicia a varredura na raiz do cache, então um seletor que abrange muitas entradas é dividido em várias páginas e os diretórios pendentes são percorridos novamente em cada uma. Um lote maior reduz o número de páginas e a travessia repetida, ao custo de mais memória por requisição.
