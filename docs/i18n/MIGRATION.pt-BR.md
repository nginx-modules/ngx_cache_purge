# ngx_cache_purge

[README](README.pt-BR.md) · [Diretivas](DIRECTIVES.pt-BR.md)

<a id="migration"></a>

## Migração

<a id="queue-and-status-changes"></a>

### Mudanças na fila e no status

Mudanças na estrutura SHM exigem reinício completo. A sintaxe método/ACL e os manipuladores de protocolo são preservados. v4 usa JSON por padrão, códigos correspondentes no cabeçalho e no corpo e `200 no_match` para entradas ausentes. `cache_purge_legacy_status` apenas gera um aviso. Atualize os clientes conforme o [contrato HTTP](../HTTP_RESPONSES.md). A capacidade inclui tarefas atribuídas; a sobrecarga aguarda admissão. Duplicatas ativas podem agendar outra passagem.

Status acrescenta campos e mantém os nomes existentes. `requests.overflow` agora conta esperas de admissão. Métricas são aproximadas, com acumuladores de 64 bits. Compilação com threads registra automaticamente `default` quando referenciado; use pool nomeado para isolar I/O. Configuração apenas de status aloca SHM.

Gerações e REFRESH são opções explícitas na v4.0. Vincule `cache_purge_key` e use `$cache_purge_key` como chave nativa inteira em todos os locations participantes. Isso muda nomes físicos; arquivos legados ficam frios, aguardando expiração nativa ou limpeza legada explícita. Preserve marcadores de estado junto com o cache. Locations PURGE existentes não ganham REFRESH. Usuários do PR60 experimental precisam configurar endpoint/perfil e paginação; resposta ilimitada, inferência URI/Host e expansão implícita de métodos do PR60 não são compromissos de compatibilidade.

<a id="enabling-namespace-persistence"></a>

### Ativar a persistência do namespace

As chaves de geração são opt-in (veja acima). Preservar a época e as regras de um namespace entre reinicializações ordenadas é um opt-in adicional com pré-requisitos. O contrato está em [operação com chaves de geração](OPERATIONS.pt-BR.md#the-clean-restart-contract); a referência, em [diretivas](DIRECTIVES.pt-BR.md#cache_purge_namespace).

1. Execute o master e seus workers como usuários diferentes. Um master root com `user nobody;` (ou qualquer outro usuário worker) atende. Um master que não é root, `user root` e nginx rootless não atendem: uma execução assim nunca restaura nem publica um snapshot, e não existe opt-in. Ela roda sem persistência (`degraded_reason: same-uid`) apenas enquanto o registro de linhagem puder ser revogado, isto é, enquanto o diretório pai do diretório de estado pertencer ao master e não puder ser gravado pelo grupo nem por outros; caso contrário seu cache está desativado e as requisições passam direto com a mesma causa. Somente o Linux fornece os backends de bloqueio e de descritor necessários.
2. Prepare o diretório pai do diretório de estado. Ele deve pertencer ao usuário do master e não poder ser gravado pelo grupo nem por outros, porque o registro de linhagem é gravado ao lado do diretório. Para um master root e o diretório de estado `/var/lib/nginx/cache-purge`:
   ```sh
   install -d -o root -g root -m 0755 /var/lib/nginx
   ```
   O master cria o próprio diretório de estado com modo `0700` quando ele falta. Se uma versão anterior o deixou pertencendo ao usuário worker, devolva-o uma vez: `chown root /var/lib/nginx/cache-purge && chmod 0700 /var/lib/nginx/cache-purge`. Um volume montado deve apresentar ao master a mesma propriedade.
3. Prepare o local do diretório de controle. O módulo cria `/var/lib/ngx-cache-purge` com modo `0700` no primeiro uso; seu pai (`/var/lib`) deve pertencer ao usuário do master e não poder ser gravado pelo grupo nem por outros, e o local deve ser gravável pelo master. Em um contêiner, certifique-se de que não seja uma montagem somente leitura ou pertencente ao worker. Se um lease não puder ser publicado ali, o cache do namespace fica desativado (`control-directory`).
4. Mantenha o diretório local. Sistemas de arquivos de rede, e um diretório de estado compartilhado entre hosts ou entre versões diferentes do módulo, estão fora da garantia de confiança.
5. Declare o namespace, vincule-o com `cache_purge_key`, use `$cache_purge_key` como chave de cache nativa e inicie o nginx. Verifique o log e a resposta de status: um namespace saudável não mostra nenhum campo `persistence`. A primeira inicialização é uma inicialização a frio por definição, porque ainda não existe snapshot.
6. Pare o nginx de forma ordenada para que o primeiro snapshot seja confirmado, então inicie novamente: a resposta de status mantém a mesma `epoch` e entradas intocadas voltam a ser HIT. Um desligamento irregular, uma interrupção antes de o snapshot terminar ou uma execução degradada rotaciona a época na inicialização seguinte, e toda entrada volta a ser uma falha de cache.

Um reload nunca reavalia o ambiente: trocar o usuário worker ou corrigir um diretório só produz efeito após uma reinicialização completa. Trocar o tamanho, o caminho ou o nome do namespace requer de qualquer forma uma reinicialização completa.

Comportamento que acompanha o binário com persistência: PURGE e REFRESH respondem `500 cache_unavailable` enquanto o cache de um namespace está desativado; invalidações que chegam depois que um snapshot de desligamento começou são recusadas, o cliente não recebe resposta de sucesso e o log nomeia a recusa; e `namespaces[].epoch` na resposta de status é preservado entre reinicializações limpas e confiáveis em vez de mudar a cada reinicialização completa. Veja [respostas HTTP](../HTTP_RESPONSES.md).

<a id="resetting-and-recovering-namespace-state"></a>

### Redefinir e recuperar o estado do namespace

O módulo nunca exclui um snapshot ou um registro de linhagem, e não pode detectar uma reversão completa realizada fora do limite assumido. Uma redefinição é, portanto, uma ação do operador com um limite definido:

| Ação | Efeito |
|---|---|
| Excluir apenas os arquivos de estado (`<hex(name)>.state`, marcadores, arquivos de época) ou apenas o registro de lease | O snapshot antigo nunca é restaurado: a inicialização seguinte é a frio, grava um snapshot e um lease novos, e as reinicializações a quente retomam após sua própria confirmação limpa |
| Excluir os arquivos de estado e o registro de lease, ou configurar um caminho de estado realmente novo | Tudo é redefinido imediatamente: a inicialização seguinte é uma inicialização a frio silenciosa |
| Apenas reparar permissões | Não é uma recuperação. A restauração automática volta a confiar em um caminho reparado; após qualquer violação use uma das linhas acima |

Use a redefinição quando o diretório de estado, seu pai, o diretório de controle ou um ancestral esteve gravável por um atacante ou pelo usuário worker em algum momento; quando um worker foi comprometido, mesmo que nenhum atacante tenha gravado no diretório de estado, porque as regras vivem na memória compartilhada e o próximo desligamento limpo torna persistente tudo o que um worker hostil alterou ali; quando um snapshot ou registro de linhagem foi substituído fora do módulo; depois de uma execução degradada quando nenhum estado antigo pode permanecer; antes de atualizar de volta para uma versão com persistência depois que uma versão sem persistência foi executada (veja [Reverter](#rolling-back)); ou quando o log nomeia uma restauração recusada e um estado limpo é preferível a esperar a próxima confirmação limpa.

Uma inicialização recusada ou degradada nunca é motivo para limpar o diretório de cache do NGINX: os arquivos de cache levam a época na chave, de modo que uma época rotacionada os torna inalcançáveis por si só, e eles expiram pelo gerenciador de cache normal.

<a id="binary-upgrade"></a>

### Atualização binária

Um master que inicia enquanto o anterior ainda está vivo encontra o bloqueio de estado mantido e desativa o cache de cada namespace persistente por toda a sua vida, com o motivo `lock-contention`: requisições passam direto para a origem e PURGE e REFRESH respondem `500 cache_unavailable`. Nada reativa o cache em tempo de execução; nem um reload nem o encerramento do master antigo mudam isso. Após uma atualização binária (`USR2`), reinicie o nginx completamente para recuperar o cache. Um master que só inicia depois que o anterior terminou restaura normalmente, que é o que uma parada seguida de uma inicialização ordenadas faz.

<a id="rolling-back"></a>

### Reverter

Uma versão sem persistência de namespace deixa o diretório de estado intocado. Se uma versão assim rodar sobre um cache persistido pela versão com persistência e você atualizar de volta mais tarde, o último snapshot limpo é restaurado como estava. Sua época torna acessíveis de novo todos os arquivos de cache de antes da reversão, incluindo os objetos que receberam um PURGE enquanto a outra versão rodava, porque essa versão não pôde registrar esses PURGE. Redefina o estado antes de atualizar de volta: exclua os arquivos de estado e o registro de lease, ou configure um caminho de estado realmente novo. A inicialização seguinte será então uma inicialização a frio com uma época nova.

<a id="from-the-original-frickle-module"></a>

### Do módulo FRiCKLE original

As formas método/lista de acesso e zona/chave continuam disponíveis. Entradas ausentes retornam `200 no_match`; remova `cache_purge_legacy_status` e atualize os clientes. Para ativar o processamento em segundo plano, adicione:

```nginx
http {
    cache_purge_background_queue on;
}
```

<a id="from-nginx-selective-cache-purge-module"></a>

### De nginx-selective-cache-purge-module

Substitua o módulo; a fila já está integrada. Mapeie parâmetros anteriores para `cache_purge_queue_size`, `cache_purge_batch_size` e `cache_purge_throttle_ms`.
