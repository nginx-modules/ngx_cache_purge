# ngx_cache_purge

[README](README.pt-BR.md) · [Diretivas](DIRECTIVES.pt-BR.md)

<a id="execution-model"></a>

## Modelo de execução

Uma **tarefa** é uma operação com curinga ou `purge_all`. Um **lote** é o número de tarefas processadas por worker antes de uma pausa. Uma **etapa** é um passo limitado do percurso incremental; uma tarefa pode exigir muitas etapas.

Com chaves de geração, uma varredura física por caminho de cache e namespace agrega todas as invalidações aceitas. Páginas REFRESH são operações HTTP separadas, não tarefas da fila de limpeza.

Um namespace agrupa chaves que compartilham regras de invalidação. Sua época, seus contadores de geração e suas regras vivem na memória compartilhada. Uma reinicialização completa redefiniria cada chave para a geração 1 e tornaria inalcançável cada arquivo de cache existente, de modo que o módulo pode persisti-los em um diretório de estado e restaurá-los na inicialização seguinte — mas somente quando o estado persistido é comprovadamente confiável. Compartilhar um namespace entre caminhos de cache compartilha a invalidação, enquanto a limpeza visa apenas o caminho endereçado. Veja [ajuste de desempenho](#performance-tuning) antes da implantação.

| Requisição e configuração | Percurso dos arquivos | Conclusão HTTP |
|---|---|---|
| Chave exata legada, com ou sem Vary | Worker da requisição; Vary acrescenta um percurso | Após a operação |
| Curinga ou `purge_all`, fila desativada | Worker da requisição, percurso síncrono | Após o percurso |
| Tarefa em segundo plano, pool selecionado | Uma tarefa do pool por worker de cada vez | `202` após admissão |
| Tarefa em segundo plano sem pool utilizável | Loop de eventos do worker, etapas incrementais | `202` após enfileirar |
| Capacidade/alocação esgotada | A requisição aguarda admissão, sem percorrer arquivos | `202` após admissão |
| PURGE por gerações, qualquer formato de chave | Varredura adiada do namespace; sem abrir/remover arquivos no atendimento | `200 invalidated` após publicação e admissão |
| Endpoint REFRESH | Varredura limitada e até 32 verificações HEAD em série | JSON `200` com campos de conclusão e continuação |

As linhas sem chaves de geração descrevem o comportamento legado. Uma requisição por gerações que aguarda capacidade retorna `200` após admissão, não `202`.

Cada etapa incremental para após no máximo 64 iterações de diretório ou ao observar 5 ms decorridos, incluindo entradas ignoradas e finais de diretórios. Esses limites não restringem a duração de uma chamada de sistema isolada.

Para executar I/O de arquivos em threads, compile com `--with-threads` e declare um pool do núcleo no contexto **main**, fora de `http`:

```nginx
thread_pool default threads=2;
```

`cache_purge_thread_pool <name>` seleciona um pool nomeado em `http`, `server` ou `location`. O padrão é `default`; se referenciado sem declaração, NGINX o cria com seus parâmetros padrão. Outros nomes exigem declaração com `thread_pool`. A seleção é herdada; a primeira requisição aceita escolhe o executor da tarefa agregada. Cada worker tem seus próprios pools. Se o pool estiver cheio, a submissão é repetida após 10 ms, preservando a vaga de admissão, sem iniciar um percurso síncrono. Sem threads, no Windows, em modo de processo único ou após um reload remover o pool de uma tarefa antiga, utiliza-se o cursor incremental.

REFRESH usa o pool selecionado para um scanner adicional por worker. Subrequisições HTTP nativas rodam no loop de eventos; a thread de I/O nunca acessa seu estado.

Fila e índice usam o mutex slab para alterações estruturais. Admissão e callbacks de segundo plano usam trylock e repetição por temporizadores. Tarefas pendentes **e em execução** permanecem na rbtree de strings do núcleo por caminho; chaves completas resolvem colisões de hash. O índice custa `O(log Q)` para `Q` tarefas não concluídas; a busca do caminho é linear no número de caminhos registrados. Listas `ngx_queue_t` acompanham trabalho pendente e ativo. A primeira duplicata ativa solicita repetição; as seguintes se agregam a ela. Após o percurso atual, a repetição vai ao fim da fila, evitando descartar silenciosamente um PURGE posterior. Novos PURGE contínuos podem exigir mais passagens. A vaga só é liberada na conclusão final. I/O e formatação de respostas ocorrem fora do bloqueio.

A rbtree deduplica apenas limpeza física. Regras de geração ficam em tries de bytes limitadas, numa zona SHM separada. A varredura estrita de namespace tem identidade de índice distinta da tarefa de chave legada; decisões REFRESH entram nesse mesmo caminho de limpeza.

Fila cheia ou falha de alocação mantém a requisição aguardando admissão com temporizador de 10 ms e tratamento de desconexão do núcleo. Requisições e handlers de limpeza permanecem no worker proprietário; SHM não contém ponteiros de requisição. A leitura global de conexões HTTP/2 e HTTP/3 não é desativada. Pressão na fila não produz 429/503; um PURGE curto já lido não garante TCP Zero Window. Requisições pendentes consomem memória e conexões: aplique timeouts e políticas de admissão do núcleo ao orçamento de conexões.

Tarefas aceitas preservam chave, nome do pool e proteção de caminhos temporários durante reloads normais. Uma duplicata mais nova atualiza a proteção da tarefa pendente ou da próxima repetição. Desativar novas admissões preserva o trabalho aceito. Um worker em encerramento gracioso termina a passagem atual e não recebe outra tarefa. Saída rápida devolve a tarefa incremental incompleta à fila, sem concluir o percurso no hook de saída. O encerramento do pool do núcleo controla a vida das tarefas já submetidas às threads.

Épocas de PID/slot identificam atribuições. A cada segundo, workers verificam até 64 registros ativos por passagem e reenfileiram tarefas cujo proprietário terminou. Isso recupera atribuições abandonadas, não implementa um journal transacional. Uma falha durante alterações da lista compartilhada ou slab pode corromper o estado e exigir reinício; remoções imediatamente anteriores podem faltar nas métricas. Trabalho pendente e repetições exigem worker ativo: drene antes de parar quando a conclusão for necessária. A fila não é durável.

Layouts internos da fila não constituem ABI de atualização. Ao trocar por uma compilação com layout diferente, faça reinício completo, drenando previamente o trabalho que precisa terminar. Reloads da mesma compilação reutilizam a zona.

A remoção é best effort. `202` confirma aceitação, não remoção concluída; um percurso concluído não é um snapshot atômico. Requisições concorrentes podem criar entradas durante ou depois dele; erros de arquivo são registrados. Percursos com curinga e de cache inteiro removem arquivos sem atualizar sincronamente cada nó nativo. Operações exatas e Vary invalidam os nós correspondentes.

Passagens com falha são repetidas após 100 ms, 1 s e 10 s, até três vezes. Tarefas adiadas conservam a vaga de admissão/deduplicação e permitem outras tarefas. Um novo PURGE reinicia essa janela. Esgotadas as tentativas, a tarefa é retirada com erro no log; consulte `cleanup.exhausted` e repita após corrigir o armazenamento. A invalidação por gerações continua eficaz mesmo se a limpeza física falhar. Arquivos ausentes são corridas esperadas; arquivos malformados são ignorados sem repetição infinita.

<a id="the-clean-restart-contract"></a>

### O contrato de reinício limpo

O contrato é: restaurar somente o que é confiável; caso contrário, iniciar a frio; nunca ressuscitar.

- **Inicialização a frio.** Uma inicialização que não encontra um snapshot confiável começa com uma época nova de dez dígitos do CSPRNG do sistema operacional. Cada arquivo de cache existente do namespace permanece inalcançável até ser solicitado de novo, de modo que a origem vê falhas de cache para todo o namespace até que o cache esteja quente. Entradas invalidadas nunca voltam: seus arquivos carregam a época antiga ou uma geração abaixo da linha de base restaurada.
- **Restauração a quente.** O master restaura `<hex(name)>.state` somente quando todas estas condições valem: nenhum marcador dirty `<hex(name)>.running`; um lease de restauração CLEAN em `/var/lib/ngx-cache-purge` que nomeia exatamente este caminho de estado, esta época, este serial e esta baseline; um diretório pai do diretório de estado que pertença ao master e não possa ser gravado pelo grupo nem por outros; um snapshot e um registro de linhagem que sejam arquivos regulares pertencentes ao master, com um único link e sem permissões para grupo ou outros; um registro de linhagem cujo digest SHA-1 dos bytes completos do snapshot e de seus campos de cabeçalho corresponda; e um snapshot que passe pela validação completa de formato em um modelo temporário privado antes que qualquer estado compartilhado seja tocado. Qualquer falha é registrada com seu motivo e o namespace inicia a frio; nada é restaurado parcialmente.
- **Estado não confiável nunca ressuscita.** Uma execução degradada revoga a restauração automática antes de servir envenenando o registro de linhagem; uma execução que não consegue publicar um lease RUNNING antes de sua primeira mutação não faz cache nenhum. O módulo nunca exclui o snapshot nem o registro de linhagem.
- **Sem época segura, sem cache.** Quando nenhuma época segura pode ser estabelecida — sem aleatoriedade do sistema operacional, com um diretório de estado que não pode ser usado de forma durável, com um segundo master vivo mantendo o bloqueio, ou com um pai de linhagem ou diretório de controle não confiáveis — o cache do namespace é desativado e cada requisição passa direto para a origem até o nginx ser reiniciado. Não há fallback para um contador previsível.
- **A persistência nunca para o nginx.** Cada caso acima é registrado e exibido na [resposta de status](DIRECTIVES.pt-BR.md#cache_purge_queue_status) como `persistence: degraded` ou `disabled` com um `degraded_reason`; veja a [tabela de causas](DIRECTIVES.pt-BR.md#namespace-degraded-and-disabled-modes).

<a id="shutdown-early-and-final-snapshots"></a>

### Desligamento: snapshots antecipado e final

| Implantação | O que acontece em SIGTERM/SIGQUIT | Após um kill forçado |
|---|---|---|
| Master em primeiro plano (`daemon off`, por exemplo um contêiner que executa o nginx em primeiro plano) e modo de processo único | Uma thread watchdog pertencente ao master observa o desligamento e tira um snapshot antecipado limitado e de melhor esforço enquanto os workers ainda estão saindo; a saída final do master confirma de novo | O CLEAN antecipado sobrevive se foi concluído; caso contrário o marcador dirty permanece e a inicialização seguinte é a frio |
| `daemon on` padrão | O módulo deliberadamente não inicia watchdog em um master daemon, portanto nenhum snapshot antecipado é tirado; somente a saída final do master confirma. Em um reload ele só se prende enquanto uma thread watchdog de uma encarnação anterior ainda estiver rodando | A inicialização seguinte é a frio |

O snapshot antecipado é limitado: no máximo 50 tentativas separadas por cerca de 100 ms (aproximadamente cinco segundos), sem repetição sem limite e sem E/S de arquivo no tratador de sinais. A primeira tentativa marca o namespace como draining: toda invalidação PURGE ou REFRESH posterior é rejeitada e registrada, e o cliente não recebe resposta de sucesso, de modo que nenhuma mutação pode seguir o snapshot que remove o marcador dirty.

Ambos os snapshots usam uma única ordem de publicação: snapshot → registro de linhagem confiável → lease CLEAN → remoção do marcador running com o fsync de seu diretório. Cada janela — escrita, fsync, close, rename, fsync de diretório, publicação de linhagem ou lease, remoção do marcador — falha de forma fechada (fail-closed): o marcador dirty permanece ou é restaurado, e uma publicação que falha nunca relata um estado limpo confirmado.

| Snapshot antecipado | Snapshot final | Resultado para a inicialização seguinte |
|---|---|---|
| ok | ok | reinício CLEAN normal |
| ok | falha | o CLEAN antecipado é mantido; o marcador dirty não é recriado |
| falha | ok | o snapshot final cobre |
| falha | falha | nenhum CLEAN confiável; a inicialização seguinte rotaciona a época |

Um `<hex(name)>.*.tmp` obsoleto deixado por uma falha é varrido na inicialização seguinte sob o bloqueio de estado. Um SIGKILL arbitrário não é coberto por nenhuma promessa: um kill durante um snapshot deixa no máximo um arquivo temporário e o marcador dirty, e a inicialização seguinte é a frio. Somente os pontos de confirmação e os instantes de falha testados são fail-closed.

`nginx -t` e `nginx -T` nunca criam um watchdog, registram tratadores atfork ou gravam estado persistido. Um reload mantém o estado do namespace na memória compartilhada, o master mantém seus descritores, novos workers e auxiliares de cache voltam a fechar seus descritores herdados, e em uma execução que tem watchdog (master em primeiro plano ou modo de processo único) o ciclo mais recente é publicado para ele. Uma rebaixa em tempo de execução, por exemplo um watchdog que não pode ser reiniciado após um fork, revoga a restauração pelo restante da execução: ela degrada o namespace, ou desativa seu cache quando o registro de linhagem não pode ser revogado, e em ambos os casos nenhum snapshot antecipado nem final é mais gravado para ele.

Uma exceção estreita a "a persistência nunca para o nginx": o master bloqueia todos os sinais apenas em torno da criação da thread watchdog e sempre restaura a máscara anterior. Se a máscara ainda não puder ser restaurada após uma nova tentativa limitada, o processo registra `[emerg]` e sai com status 2, porque um nginx de processo único que continuasse rodando com TERM/HUP bloqueados nunca mais poderia ser parado ou recarregado. Isso é estado de controle de processo irrecuperável, não uma política de falha de persistência; a indisponibilidade comum do watchdog continua degradando e servindo.

<a id="mutation-commits-and-snapshots"></a>

### Confirmações de mutação e snapshots

Uma invalidação de geração é uma sequência durável, não um único armazenamento: começa sob o bloqueio do namespace, avança o serial, aplica a mudança de regra (uma regra exata ou por prefixo, ou a redefinição de todo o namespace), publica a geração que torna a regra visível para as buscas e confirma. O estado compartilhado registra a evidência de confirmação — `committed_serial`, `mutation_in_progress`, `poisoned`, visíveis na [resposta de status](DIRECTIVES.pt-BR.md#cache_purge_queue_status) — e cada snapshot a consulta antes de publicar: enquanto uma mutação está inacabada, nenhum snapshot pode se publicar limpo. A tentativa antecipada apenas se recusa; a tentativa final se recusa e trava `poisoned`, porque os workers já se foram e evidência inacabada significa um mutador morto. Um worker morto entre os passos duráveis deixa, portanto, evidência que mantém o marcador dirty no lugar, e a inicialização seguinte rotaciona a época em vez de jamais revogar uma entrada invalidada.

Os passos readquirem o bloqueio do namespace entre si, de modo que um worker morto no meio de uma mutação libera o bloqueio em vez de travar o namespace. Um travamento fica fora do escopo por decisão de projeto: os mutexes de zona compartilhada do nginx não são robustos, então um processo morto enquanto mantém o mutex de admissão ou o do namespace deixa esse mutex bloqueado até uma reinicialização completa. Esse estado não é recuperado e não se afirma que seja; o marcador dirty ainda faz a inicialização seguinte falhar de forma fechada.

<a id="trust-model"></a>

### Modelo de confiança

- **Privilégios reais, não rótulos.** A confiança é decidida a partir do UID efetivo do master e do usuário worker da configuração principal. Um master que não é root não pode trocar de usuário, então seus workers sempre compartilham seu UID; um master root com `user root` também. Um master e workers com o mesmo UID não têm domínio de confiança separado, e não existe opt-in: uma execução assim nunca restaura nem publica um snapshot. Ela roda sem persistência (uma época nova em memória, invalidação mantida em memória, nenhum estado restaurável é gravado) apenas enquanto o registro de linhagem puder ser revogado, isto é, enquanto o diretório pai do diretório de estado pertencer ao master e não puder ser gravado pelo grupo nem por outros. Caso contrário o cache é desativado e as requisições passam direto, com a causa ainda mostrada como `same-uid` e `persistence: "disabled"`. Um worker comum totalmente comprometido não obtém canal algum para um master root: não mantém descritor algum para o diretório de estado após `init_process`, não pode destravar o que não mantém mais e não pode manter o bloqueio vivo depois que o master sai.
- **Caminhos protegidos.** O diretório de estado, seu diretório pai (que contém o registro de linhagem), o diretório de controle `/var/lib/ngx-cache-purge` e seu pai, e cada ancestral relevante devem permanecer não graváveis por um atacante durante toda a vida do cache. O código rejeita caminhos atualmente não confiáveis; ele não detecta, e não pode detectar, uma reversão completa realizada fora do limite assumido. Após qualquer violação desse tipo o operador deve redefinir o estado ou usar um caminho novo (veja o [guia de migração](MIGRATION.pt-BR.md#resetting-and-recovering-namespace-state)); reparar permissões por si só não é um procedimento de recuperação, e uma âncora de confiança não reversível está fora do escopo.
- **Integridade de linhagem, não autenticação.** O registro de linhagem vincula o snapshot completo com uma cadeia SHA-1 de buffer único. Ele detecta um corpo substituído ou revertido escrito de dentro do diretório de estado; não é autenticação contra um escritor malicioso com o mesmo UID, que desde o início nunca obtém um namespace restaurável.
- **O que a fronteira não protege: as próprias regras.** As regras, a época e os contadores de geração vivem na memória compartilhada, na qual qualquer worker pode gravar. Um desligamento limpo as torna persistentes como estão, e o master não consegue distinguir um PURGE legítimo de uma alteração feita por um worker comprometido. Redefina o estado após qualquer comprometimento de um worker (veja o [guia de migração](MIGRATION.pt-BR.md#resetting-and-recovering-namespace-state)); caso contrário a próxima reinicialização restaura as regras alteradas como confiáveis.
- **Bloqueios OFD do Linux.** O master assume um bloqueio exclusivo open-file-description em `<state-directory>/.lock` e mantém os descritores do diretório de estado e do bloqueio durante toda a execução; workers, o gerenciador de cache e o carregador de cache apenas fecham descritores herdados. OFD cobre somente o bloqueio e o tempo de vida da descrição de arquivo aberta, e não dá nenhuma garantia de plataforma mais ampla. Não há fallback para bloqueio de processo legado nem processo de bloqueio separado: sem o backend de descritor ancorado ou o backend OFD, o namespace roda sem persistência. Um segundo master vivo (atualização binária, segundo contêiner) desativa o cache do namespace por toda a vida desse master em vez de arriscar dois escritores. Nada o reativa em tempo de execução, nem mesmo depois que o primeiro master termina e libera o bloqueio; apenas um master que inicia depois que o anterior terminou restaura normalmente (veja o [guia de migração](MIGRATION.pt-BR.md#binary-upgrade)).
- **Descritores retidos.** Um worker que de alguma forma mantivesse uma cópia do descritor de bloqueio herdado antes de `init_process` ser executado poderia manter o bloqueio vivo depois que o master termina. O bloqueio continua mantido até esse processo desaparecer; um master que inicia enquanto isso o encontra mantido e roda com o cache desativado (`lock-contention`) por toda a sua vida, de modo que uma reinicialização completa ainda é necessária. Essa janela ocorre antes de qualquer requisição ser processada, e o cgroup de um contêiner recolhe os processos restantes; uma implantação em um host aceita isso como risco residual.
- **Escopo de plataforma.** A persistência é implementada para Linux com o backend relativo ao descritor e bloqueios OFD. Em outras plataformas POSIX um namespace roda sem persistência. No Windows a verificação prévia de confiança, o passo de bloqueio, as verificações de linhagem e lease e a restauração são excluídos na compilação, e o Windows está fora do contrato de persistência suportado. Como é construído, um namespace no Windows portanto sobe como ativo e sua entrada de status não mostra campo `persistence`, mas nada nunca é restaurado, enquanto um snapshot ainda é gravado no desligamento. Isto descreve o binário, não um comportamento suportado.
- **Exclusões.** Estado compartilhado entre versões diferentes do módulo e sistemas de arquivos de rede estão fora da garantia de confiança; um reload que encontra outro layout de estado compartilhado ou um snapshot de outra versão de formato é recusado em vez de interpretado.

<a id="origin-load"></a>

### Carga na origem

- Uma inicialização a frio, por qualquer motivo (primeira inicialização, desligamento irregular, snapshot com falha ou não confiável, execução degradada), muda a época: cada arquivo de cache existente do namespace torna-se inalcançável e cada requisição é uma falha de cache na origem até que o cache esteja quente de novo. Programe as reinicializações de acordo e espere tráfego para a origem proporcional ao tamanho do namespace.
- Um namespace desativado passa cada requisição direto para a origem até o nginx ser reiniciado; o módulo nunca volta atrás em tempo de execução, de modo que um ambiente oscilante não pode ligar e desligar o cache.
- Uma restauração a quente mantém a época e as regras, mas o carregador de cache nativo ainda precisa reconstruir seu próprio índice em memória compartilhada a partir do disco antes que os HITs sejam retomados. O módulo não altera nem mede essa passagem; não existe medição de HIT/MISS nem de amplificação da origem após reinicialização para esta implementação.
- Uma falha de persistência durante o desligamento pode atrasar o snapshot antecipado em até cerca de cinco segundos antes que o snapshot final rode. Dê margem ao tempo limite de parada; um kill que chega antes de qualquer snapshot ser concluído deixa a inicialização seguinte a frio.

<a id="reading-cache-files"></a>

### Leitura de arquivos de cache no modo de gerações

Um navegador de cache, pré-carregador ou relatório de uso não pode deduzir a validade da geração apenas pelos arquivos: arquivos obsoletos podem permanecer após a invalidação, mesmo sem substituto. A linha `KEY:` de um arquivo de geração é `p4:<namespace>:<epoch>:<generation>:<logical key>`. O [endpoint de status](DIRECTIVES.pt-BR.md#cache_purge_queue_status) expõe o estado do namespace. A geração vigente de uma chave é `baseline`, salvo se uma regra exata ou de prefixo a elevou; essas regras não aparecem na resposta.

| Estado do namespace do arquivo | Resultado |
|---|---|
| Namespace ausente da lista | `unknown` |
| A época do arquivo difere de `epoch` | `stale` |
| A época coincide; a geração do arquivo é inferior a `baseline` | `stale` |
| A época coincide; a geração é pelo menos `baseline`; `rules` é `false` | `live` |
| A época coincide; a geração é pelo menos `baseline`; `rules` é `true` | `unknown` |

Aqui, **live** significa apenas que o arquivo não está obsoleto pela geração do namespace; não confirma a atualidade do conteúdo, a validade do TTL nem um HIT no cache NGINX. Com `namespaces_complete=false`, as entradas retornadas continuam utilizáveis e os namespaces omitidos são desconhecidos.

Um arquivo de geração superior com o mesmo namespace, época e chave lógica prova que o arquivo de geração inferior está obsoleto: a geração vigente nunca diminui dentro de uma época. Nos demais casos, mantenha o resultado unknown.

Leia o status antes e depois da varredura, associando as entradas pelo nome do namespace. Use os resultados baseados no status somente se o namespace estiver nas duas respostas e `epoch`, `baseline` e `serial` não mudarem. Estado ausente ou alterado invalida os resultados daquele namespace. Compare épocas apenas por igualdade. Essas observações não impedem invalidações posteriores.

Uma fila de limpeza vazia não comprova validade. Uma requisição iniciada antes da invalidação pode gravar um arquivo da geração antiga após o término da limpeza. O arquivo permanece até outra limpeza ou sua remoção pelo cache nativo. A limpeza também atinge apenas o caminho de cache da location de PURGE, enquanto um namespace pode ser compartilhado entre vários caminhos.

---

<a id="performance-tuning"></a>

## Ajuste de desempenho

Os controles têm funções distintas: `queue_size` limita trabalho não concluído, `batch_size` agrupa tarefas por worker e `throttle_ms` espaça os lotes. Meça latência, contenção de disco e idade da fila antes/depois. Mais capacidade não aumenta a vazão de drenagem.

São configurações iniciais, não resultados de desempenho de hardware. As colunas omitem o prefixo comum `cache_purge_`.

| Carga / orçamento de armazenamento | `queue_size` | `batch_size` | `throttle_ms` |
|---|---:|---:|---:|
| Host ou armazenamento limitado | 512 | 5 | 25ms |
| Ponto de partida geral | 2048 | 20 | 10ms |
| Armazenamento rápido com capacidade livre medida | 8192 | 50 | 5ms |
| Rajadas curtas com drenagem conservadora | 8192 | 5 | 50ms |

Exemplo da configuração geral:

```nginx
cache_purge_background_queue on;
cache_purge_queue_size        2048;
cache_purge_batch_size        20;
cache_purge_throttle_ms       10ms;
```

Fila maior absorve rajadas, mas chegada sustentada acima da capacidade de conclusão acaba enchendo-a. Estime a folga adicional por `max(0, arrival_rate - completion_rate) * burst_seconds` tarefas, usando taxas em tarefas/s após deduplicação. Reserve margem para durações desiguais e backlog existente. A espera acrescenta requisições/conexões abertas: inclua sua memória e FDs no orçamento quando o armazenamento satura.

<a id="memory-sizing"></a>

### Dimensionamento de memória

O tamanho configurado da zona é calculado a partir das estruturas nativas:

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

| Componente | Memória reservada ou usada |
|---|---|
| Reserva de tarefas | `Q * S`, incluindo arredondamento slab e nomes de chave/pool embutidos |
| Métricas de um caminho | `R * NGX_MAX_PROCESSES`, mais alinhamento; 192 KiB com passo de 192 bytes e 1024 slots |
| Controle da fila | `H`, incluindo proprietário de processo e vetores de épocas |
| Reserva de caminhos | `M`, incluindo nomes, raízes rbtree, alinhamento e vetores de métricas |
| Zona mínima | Oito páginas nativas |

No layout LP64 medido (`I=184`, `H=20576`, registro de caminho 104 bytes e de métricas 144), linha de cache de 64 bytes, páginas de 4 KiB e um caminho de 20 bytes, a fórmula resulta em:

| Capacidade | Bytes da zona | MiB da zona |
|---:|---:|---:|
| 512 | 1654784 | 1.58 |
| 2048 | 5373952 | 5.12 |
| 8192 | 20242432 | 19.30 |

A alocação efetiva da tarefa é `I + index_bytes + 1 + pool_name_bytes` antes do arredondamento slab. O índice embutido contém um byte de ação e a chave legada ou o nome do namespace da varredura; `purge_all` legado guarda só a marca. Capacidade limita pendentes e ativas juntas. Estruturas nativas, linha de cache, `NGX_MAX_PROCESSES` e caminhos determinam o resultado; Windows e 32 bits diferem. Registros de proteção de reload consomem SHM adicional. A alocação pode falhar antes do limite de tarefas.

Memória de processo é separada. Cada percurso ativo usa buffer fixo de chave, buffer de caminho reutilizável e frame fixo por diretório aberto. Frames guardam comprimentos de prefixo sem copiar ancestrais: armazenamento `O(depth + longest_path)`, independente da quantidade de arquivos. Streams de diretório têm buffers da plataforma. Requisições esperando mantêm pequeno contexto de temporizador/limpeza, sem cursor. Pilhas e pools do núcleo têm custos separados.

O namespace tem tamanho SHM próprio. Um scanner REFRESH usa buffer/contexto LP64 fixo de 283864 bytes (32 entradas), mais frames e até 32 subrequisições no pool HTTP. Concluir a página libera essa requisição; continuar inicia outra. Esperas adicionais não alocam vetores de candidatos.

<a id="throughput-and-latency"></a>

### Vazão e latência

Para um worker continuamente ocupado, uma aproximação útil é:

```text
B = tasks completed in a batch
T = throttle delay in milliseconds
D = elapsed batch processing time in milliseconds, including slice waits
rate_per_worker ~= 1000 * B / (D + T) tasks/s
```

Ignorar `D` produz o teto apenas de agendamento `1000 * B / T`: 1000 tarefas/s por worker nos padrões. Não é taxa de remoção de arquivos nem medição. Dez tarefas que levam 200 ms no total com pausa de 10 ms resultam em cerca de 47,6 tarefas/s. Workers compartilham armazenamento; multiplicar pela quantidade de workers não garante vazão. Worker ocioso pode esperar até `10 * T`, mais atraso do loop, para verificar novas tarefas.

Reduza o lote ou aumente a pausa para reduzir trabalho entre descansos. Para menor latência durante I/O, use o pool opcional. Nenhum ajuste limita uma chamada de sistema nem divide uma tarefa em thread em lotes.

---

<a id="monitoring-and-debugging"></a>

## Monitoramento e depuração

Use o [endpoint de status](DIRECTIVES.pt-BR.md#cache_purge_queue_status) para observar pendências, tarefas ativas, espera, duplicatas, remoções e HIT/MISS. `202 Accepted` confirma admissão/agregação, não remoção nem invalidação lógica imediata. Monitore latência junto com idade da fila e contenção de armazenamento.

Configure `cache_purge_traffic_class` no contexto `http`. A variável é atualizada na fase log; assim, variáveis upstream não cacheáveis como `$upstream_http_*` são lidas após o recebimento dos cabeçalhos da resposta. O detalhamento aparece em `responses.by_class`; valores sem correspondência entram apenas nos totais. A zona SHM mantém três slots entre reloads. Um reload que exija um quarto nome novo é recusado, e `nginx -t` não detecta esse limite. Consulte [cache_purge_traffic_class](DIRECTIVES.pt-BR.md#cache_purge_traffic_class).

| Nível | Condição |
|---|---|
| `warn` | Chave excessiva, pool removido ou parâmetro limitado |
| `error` | Acesso negado, falha de busca no cache/perfil REFRESH, tentativas de limpeza esgotadas; falha de pool do núcleo ou leitura Windows |
| `crit` | Falha de abertura/stat/remoção ou operação de diretório; leitura POSIX do núcleo |
| `alert` | Falha ao fechar arquivo; master e workers com o mesmo UID (`same-uid`); um marcador de época que não pode ser tornado durável; nenhuma época segura (cache desativado); um snapshot que não cabe na zona compartilhada; watchdog indisponível |
| `emerg` | Configuração inválida, SHM incompatível, redimensionamento ou falha de alocação de metadados no reload; uma máscara de sinal irrestaurável, seguida de `exit(2)`. Persistência do namespace: um marcador dirty que não pode ser criado, sincronizado ou substituído, ou um marcador de época que não pode ser criado; um passo de reversão que falha ao desfazer uma inicialização abortada; dois namespaces que resolvem para o mesmo diretório de estado ou usam o mesmo inode de bloqueio; um reload que não encontra estado compartilhado utilizável ou encontra identidade de namespace alterada |
| `debug` | Contexto adicional de requisição/percurso |

Diagnósticos de persistência do namespace (todos com o prefixo `ngx_cache_purge: `; mensagens no nível do namespace também incluem seu nome):

| Tema da mensagem | Nível | Significado |
|---|---|---|
| `master and worker processes run as the same user` | `alert` | Execução sem persistência enquanto o registro de linhagem puder ser revogado, `same-uid`; caso contrário segue o alert `no safe cache epoch` e o cache é desativado com a mesma causa |
| `cannot create state directory`, `cannot open state path`, `must be owned by the user running the nginx master`, `cannot restrict the state directory` | `warn` | Execução sem persistência, `state-directory`; corrija dono e modo e reinicie |
| `no fork-safe open-file-description lock backend`, `cannot open namespace lock`, `namespace lock file is not a regular file` | `warn` | Execução sem persistência, `state-lock` |
| `is locked by another live nginx master` | `warn` | Cache desativado, `lock-contention`; um segundo master não é suportado |
| `the parent directory of the state path must be owned by the user running the nginx master` | `warn` | Cache desativado, `parent-directory` |
| `cannot precommit a running restore lease` | `alert` | Cache desativado, `control-directory` |
| `cannot create a running marker`, `cannot sync the running marker`, `cannot replace` | `emerg` | O marcador dirty não pôde ser criado nem tornado durável; o cache do namespace está desativado (`state-directory`) e o alert `no safe cache epoch` segue |
| `cannot create a new epoch` | `emerg` | Um marcador de época não pôde ser criado (erro de E/S); a execução fica degradada (`state-directory`) ou, quando o registro de linhagem não pode ser revogado, desativada |
| `no safe cache epoch can be established` | `alert` | Cache desativado: `no-entropy` quando o CSPRNG do sistema operacional está indisponível, caso contrário o estado persistido está inutilizável (um marcador que não pôde ser tornado durável, um diretório pai ou de controle não confiável, ou um resultado degradado cujo registro de linhagem não pôde ser revogado); reinicie depois de corrigir a causa |
| `resolve to the same state directory`, `use the same lock inode` | `emerg` | Dois namespaces apontam para o mesmo diretório ou o mesmo inode de bloqueio; toda a inicialização é abortada com uma reversão |
| `has no shared state`, `has no initialized shared state`, `has no active master persistence registry`, `changes state path`, `has shared state version`, `cache purge namespace zone identity changed` | `emerg` | Um reload não encontrou estado compartilhado utilizável ou encontrou identidade de namespace alterada; é necessária uma reinicialização completa |
| `cannot restore state directory mode during rollback`, `cannot remove new state directory` | `emerg` | Um passo de reversão falhou ao desfazer uma inicialização abortada; verifique o diretório de estado antes de reiniciar |
| `refusing to restore the persisted state` | `warn` | Inicialização a frio com uma época nova; a mensagem nomeia o lease, a linhagem ou o contrato de formato que falhou e a redefinição pelo operador |
| `was not shut down cleanly; rotating its epoch` | `warn` | Marcador dirty encontrado; inicialização a frio |
| `running non-persistent for this run` | `warn` | Modo degradado com a causa; a invalidação continua funcionando em memória, mas nenhum snapshot antecipado nem final é mais gravado para o namespace e a inicialização seguinte é a frio |
| `is draining for a shutdown snapshot; the invalidation is rejected`, `nginx is shutting down; the purge request is rejected` | `warn` | Um PURGE/REFRESH tardio durante o desligamento foi rejeitado |
| `refusing to publish a clean snapshot because a generation mutation is unfinished` | `error` | O marcador dirty é mantido; a inicialização seguinte rotaciona |
| `the early shutdown snapshot attempt budget is exhausted` | `warn` | O snapshot final tenta mais uma vez |
| `cannot restore the master signal mask ... exits now` | `emerg` | O processo sai com status 2; corrija o ambiente que fez `pthread_sigmask` falhar |
| `runs with its cache disabled; the purge request is refused` | `warn` | PURGE/REFRESH respondeu `500 cache_unavailable` |

Diagnósticos usam funções nativas de log NGINX e começam com `ngx_cache_purge: `. NGINX fornece nível, timestamp, IDs de processo/thread, texto errno e contexto de requisição/configuração. Mensagens de arquivos indicam a operação real e o caminho entre aspas; falhas de namespace/REFRESH identificam objeto e motivo da rejeição. Use parser padrão do error log NGINX e filtre o prefixo.

Mensagens de depuração usam `NGX_LOG_DEBUG_HTTP` e exigem compilação `--with-debug` e `error_log /var/log/nginx/error.log debug;`.

Pressão na fila aparece nas métricas de espera, sem aviso por tentativa. Arquivo já desaparecido é corrida esperada, sem diagnóstico do módulo. Mensagens de auxiliares do núcleo — parser, alocador, I/O e pools — conservam o formato nativo; consulte o log completo ao diagnosticar falhas.

```bash
tail -f /var/log/nginx/error.log | grep 'ngx_cache_purge:'
```

Veja [verificações de log](../../t/TESTING.md#logging-contracts) para diagnósticos testados.

---

<a id="troubleshooting"></a>

## Solução de problemas

| Sintoma | Verificação ou ajuste |
|---|---|
| Latência do worker em percursos grandes | Ative a fila e o pool opcional para I/O. Operações exatas/Vary e sem fila continuam síncronas. |
| Mais requisições esperando admissão | Verifique chegada, idade da fila, pool e disco. Capacidade extra absorve rajadas; redimensionar exige reinício. |
| iowait alto | Reduza `cache_purge_batch_size`, aumente `cache_purge_throttle_ms` e limite PURGE de entrada. |
| Drenagem lenta | Meça duração das tarefas e contenção antes de aumentar lotes ou reduzir pausas. |
| O cliente espera os antigos `412`/`404` | Remova `cache_purge_legacy_status`; trate `200` com `Cache-Purge-Code: no_match`. |
| Variantes Vary restantes | Ative `cache_purge_vary_aware`; verifique resultado principal e limite de 511 bytes. |
| Trabalho aceito parece incompleto | Verifique tarefas ativas, recuperação e erros. `202` não confirma conclusão; suspeita de corrupção SHM exige reinício. |
| O status mostra `persistence: "degraded"`, `degraded_reason: "same-uid"` | O master e seus workers compartilham um UID. Rode os workers como outro usuário (`user ...;` sob um master root) e reinicie; um reload não reavalia. Até lá a invalidação funciona em memória e cada reinicialização é a frio. Este modo degradado só existe enquanto o diretório pai do diretório de estado for privado do master; com a mesma causa e `persistence: "disabled"`, o registro de linhagem não pôde ser revogado e o cache está desligado em vez disso. |
| `degraded_reason: "state-directory"` | Verifique se o diretório de estado existe, é um diretório, pertence ao usuário do master e não pode ser gravado pelo grupo nem por outros (`chown`, `chmod 0700`), então reinicie. |
| `degraded_reason: "state-lock"` | A plataforma não tem backend de bloqueio OFD, ou `.lock` não é um arquivo regular pertencente ao master com um único link e modo `0600`. A persistência precisa do Linux. |
| `degraded_reason: "watchdog"` | O watchdog de desligamento não pôde ser criado ou reiniciado, portanto o namespace foi rebaixado para esta execução. Nenhum snapshot antecipado nem final é mais gravado para ele: o registro de linhagem está envenenado, a inicialização seguinte é a frio e a invalidação continua funcionando em memória. Verifique o `alert` anterior quanto a erros de `pthread_create`, `pthread_atfork` ou de máscara de sinal. |
| `persistence: "disabled"`, cada requisição é uma falha de cache na origem | Leia `degraded_reason`: `no-entropy` (aleatoriedade do sistema operacional), `lock-contention` (um segundo master vivo), `parent-directory` (corrija o pai do diretório de estado), `control-directory` (corrija `/var/lib/ngx-cache-purge` e seu pai), `state-directory` (um marcador não pôde ser tornado durável), ou `same-uid` e `watchdog`: a execução seria degradada, mas o registro de linhagem não pôde ser revogado porque o diretório pai do diretório de estado não é privado do master ou o registro não pôde ser gravado, então o cache foi desativado em vez disso. Corrija a causa e esse diretório pai e reinicie; nada reativa o cache em tempo de execução. |
| Tudo é uma falha de cache após uma reinicialização | Esperado após uma inicialização a frio: um desligamento irregular, um snapshot com falha ou não confiável, ou uma execução degradada anterior rotaciona a época. Verifique no log `was not shut down cleanly` ou `refusing to restore`, e na resposta de status um modo degradado. |
| `committed_serial` está atrás de `serial` ou `mutation_in_progress: true` na resposta de status | Em um namespace ativo (sem campo `persistence`) uma mutação está em andamento; os três campos desaparecem assim que ela é confirmada. Se persistirem, um worker morreu entre os passos da mutação: todo snapshot se recusa a se publicar limpo e a inicialização seguinte rotaciona a época. Uma entrada `degraded` ou `disabled` sempre traz os três campos, mesmo nestes valores saudáveis: a simples presença deles não significa nada ali; só significam algo `committed_serial` abaixo de `serial` ou `mutation_in_progress: true`. |
| O desligamento final registra `refusing to publish a clean snapshot because a generation mutation is unfinished` | O marcador dirty é mantido e a inicialização seguinte rotaciona a época; nenhuma ação é necessária além da carga na origem de uma inicialização a frio. `poisoned` só é travado por esse snapshot final, quando os workers já saíram, então uma resposta de status normalmente não pode mostrar `poisoned: true`; não procure por isso ali. |
| PURGE ou REFRESH não obtém resposta durante um desligamento | Esperado: assim que o snapshot antecipado começa, as invalidações são rejeitadas e registradas. Tente de novo após a reinicialização. |
| PURGE ou REFRESH retorna `500 cache_unavailable` | O cache do namespace está desativado; veja a linha `persistence: "disabled"`. |

---

<a id="temporary-directories"></a>

## Diretórios temporários

Percursos ignoram diretórios temporários configurados dentro da raiz, comparando componentes completos. Nomes como `proxy_temp` não são reservados se não forem caminhos temporários configurados. Apenas arquivos regulares com nome de exatamente 32 dígitos hexadecimais podem ser removidos. Temporários numéricos ou com sufixo são ignorados, inclusive com `use_temp_path=off`.

Cada percurso valida versão nativa do cabeçalho, offsets, marcador `KEY: ` completo, CRC32 e hash chave/variante do nome, com limite fixo de 8192 bytes de chave. Arquivos malformados, truncados, de outra versão ou inconsistentes são ignorados mesmo em purge-all. Comprimentos ETag/Vary iguais ao máximo do núcleo são aceitos. A validação detecta erros de formato; não autentica arquivos maliciosos.

A raiz pode ser symlink ou junction Windows; symlinks/reparse points descendentes são ignorados. Em POSIX com detecção completa de operações relativas a descritores, filhos usam `ngx_openat_file`/`ngx_file_at_info` do núcleo com flags no-follow; a remoção é relativa ao diretório pai mantido aberto. Isso impede redirecionamento por symlink descendente substituído, mas não protege contra mover um diretório já aberto. Windows e Unix antigos usam operações nativas de caminho completo com verificação de links, preservando uma corrida de substituição. Busca/remoção exata legada também usa caminhos completos. Mantenha raízes privadas, sem escritores não confiáveis.

Use grafia canônica consistente nos caminhos. Comparações não resolvem aliases de symlink, montagem ou Unicode. Tarefas conservam sua proteção; duplicata nova atualiza pendências ou próxima repetição. A passagem ativa mantém a proteção antiga; não é a união de todas as gerações vivas de workers. Não reutilize caminhos para outro fim enquanto tarefas afetadas estiverem pendentes ou ativas.

---

<a id="testing"></a>

## Testes

O [mapa de cobertura](../TEST_COVERAGE.md) (em inglês) separa os casos testados das lacunas restantes.

Compile e execute a suíte completa em Docker:

```sh
make test-all
NGINX_VERSION=1.31.10 make test-all
```

A partir de `t/`, os serviços Compose existentes permanecem disponíveis:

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

Com o plugin Compose, substitua `docker-compose` por `docker compose`; os Makefiles detectam ambos. `nginx-test` e `make test-all` executam as sete suítes `t/*.t` pelo mesmo `prove` da CI. A imagem de integração inclui verificações nativas de auxiliares/layout e execução com pool. Compilações rigorosas sem threads exercitam o modo incremental. Cada teste com falha faz o comando falhar.

Veja [`t/TESTING.md`](../../t/TESTING.md) para compilações rigorosas, sanitizadores, Valgrind, jobs de plataforma e relatórios. Todos os jobs GitHub estão em `build-test-release.yml`.

<a id="security"></a>

## Segurança

- Restrinja os endpoints PURGE com diretivas `allow` / `deny` ou uma camada de autenticação no upstream. Nunca os exponha publicamente.
- Defina `cache_purge_queue_size` de acordo com o tráfego para limitar o consumo de memória compartilhada durante picos de solicitações.
- Considere combinar locations de purge com `limit_req` para limitar solicitações PURGE independentemente do tráfego normal.
- Modo de geração: o diretório de estado deve pertencer ao usuário que executa o master do nginx e não deve ser gravável pelo seu grupo nem por outros, e a persistência exige usuários master e worker diferentes no Linux. Uma violação, uma implantação com o mesmo UID, um segundo master vivo ou um CSPRNG do sistema operacional ausente degrada ou desativa o namespace com um status e um log visíveis em vez de parar o nginx; veja o [modelo de confiança](#trust-model) e a [tabela de causas](DIRECTIVES.pt-BR.md#namespace-degraded-and-disabled-modes). Mantenha o caminho de controle, o caminho de estado e cada ancestral não graváveis por um atacante durante a vida do cache, e [redefina o estado](MIGRATION.pt-BR.md#resetting-and-recovering-namespace-state) após qualquer violação: o módulo rejeita caminhos atualmente não confiáveis, mas não pode detectar uma reversão histórica.
- Modo de geração: cada seletor PURGE distinto pode adicionar regras, e um seletor pode ter até 8096 bytes. O esgotamento de `cache_purge_namespace` redefine o namespace, invalida todas as suas entradas e retorna `507`. Restrinja quem pode enviar PURGE e REFRESH e alerte quando o contador `full` da resposta de status aumentar.

