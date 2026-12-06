# wbserver: objetos com nome, registro e named pipes entre processos

No Windows, um `CreateEvent(L"nome")` em dois processos devolve o mesmo evento. No WinBridge cada processo Windows é um processo Linux separado. O que precisa ser visto por todos fica então num terceiro processo, o **wbserver**:
- objetos com nome (eventos, mutexes, semáforos, seções);
- o registro;
- o espaço de nomes dos named pipes.

## Como funciona

```
processo A (winbridge + app.exe)        wbserver (winbridge --server)        processo B
────────────────────────────────        ─────────────────────────────        ──────────
CreateEventW(L"Pronto")
 └ NtCreateEvent com nome
    └ wbs_call(CREATE) ──────────────►  tabela de nomes → id 7
                       ◄──────────────  id 7  (handle local aponta para ele)
                                                                         OpenEventW(L"Pronto")
                                        id 7, refs = 2  ◄──────────────── wbs_call(OPEN)
SetEvent ──── EVENT_SET ─────────────►  signaled = 1, gens[7]++, futex wake
                                                         ───────────────► acorda, TRY_WAIT ok
```

- **Um servidor por usuário e prefixo.** Ele escuta num socket Unix *abstrato* (`\0winbridge-<hash>`, sem arquivo, então funciona em qualquer sistema de arquivos), com `SOCK_SEQPACKET` e passagem de descritores (`SCM_RIGHTS`).
- **Sobe sob demanda.** O primeiro processo que usa um objeto com nome conecta. Se ninguém escuta, ele roda `winbridge --server` com fork duplo e `setsid`, fechando todos os descritores herdados. Sem isso, o pipe de status de um processo filho ficaria aberto no servidor e o pai nunca veria o filho terminar.
- **Corrida de inicialização:** se dois processos sobem servidores ao mesmo tempo, o perdedor do `bind` sai.
- **Encerramento:** o servidor sai 3 segundos depois do último cliente desconectar.
- **Processos que não usam nomes** nunca conectam.
- **Só o servidor muda estado** (`SetEvent`, aquisição de mutex, contagem do semáforo). Um processo que morre no meio de uma operação não corrompe nada.

## Esperas

O servidor não guarda filas de threads. Cada objeto tem uma palavra de 32 bits, a *geração*, num `memfd` que o servidor entrega no `HELLO` e que todo cliente mapeia. A cada mudança de estado o servidor incrementa a geração e faz `FUTEX_WAKE` nela.

Uma espera (`sync.c: wait_mixed`) repete este ciclo:
1. Lê as gerações dos objetos compartilhados e o `wb_disp_gen` local.
2. Com o lock do dispatcher, verifica os objetos locais e pede ao servidor um `TRY_WAIT` atômico dos compartilhados.
3. Se nada foi satisfeito, dorme com `futex_waitv` em todas essas palavras. Se algo mudou depois da leitura, a chamada retorna na hora, então nenhum sinal se perde.

Em kernels sem `futex_waitv` (anteriores ao 5.16), a espera faz polling de 5 ms.

| Caso | Comportamento |
|---|---|
| WaitAny | Ganha o menor índice, como no Windows: os objetos compartilhados abaixo do primeiro local sinalizado vão ao servidor primeiro |
| WaitAll só com objetos compartilhados, ou só com locais | Atômico |
| WaitAll misturando locais e compartilhados | Atômico de cada lado, mas não entre os dois lados |
| Mutex de processo morto | Quando a conexão cai, o servidor marca o mutex como abandonado. O próximo `Wait` recebe `WAIT_ABANDONED` e fica dono dele |
| `PulseEvent` | Melhor esforço (o próprio Windows documenta como não confiável) |

## Nomes

- `\BaseNamedObjects\`, `\Sessions\N\BaseNamedObjects\`, `Global\` e `Local\` são removidos: existe uma única sessão.
- Os nomes **diferenciam maiúsculas**, como no Win32.
- Uma barra invertida no resto do nome dá `ERROR_PATH_NOT_FOUND` (não há diretórios de objetos).
- Eventos, mutexes, semáforos e seções dividem o mesmo espaço de nomes. Usar um nome que já pertence a outro tipo dá `ERROR_INVALID_HANDLE`.
- `Create*` de um nome que já existe abre o objeto existente e define `ERROR_ALREADY_EXISTS` (`OBJ_OPENIF`, `STATUS_OBJECT_NAME_EXISTS`).
- `Open*` de um nome inexistente dá `ERROR_FILE_NOT_FOUND`.
- O objeto vive enquanto algum processo tiver um handle aberto para ele.

## Seções (file mappings)

| Tipo | Memória | Views |
|---|---|---|
| Pagefile (`INVALID_HANDLE_VALUE`) | `memfd` do tamanho pedido | `mmap(MAP_SHARED)` |
| Arquivo | `dup` do descritor do arquivo; cresce o arquivo até o tamanho máximo, se a proteção permitir escrita | `mmap(MAP_SHARED)`; `FILE_MAP_COPY` usa `MAP_PRIVATE` |
| Com nome | o servidor guarda o descritor e envia uma cópia a cada `Open`/`Create` | as mesmas páginas em todos os processos |

As views ficam em endereços alinhados a 64 KiB e aparecem no `VirtualQuery` como `MEM_MAPPED`. `UnmapViewOfFile` aceita qualquer endereço dentro da view, e `FlushViewOfFile` usa `msync`.

Erros iguais aos do Windows:

| Situação | Erro |
|---|---|
| Offset fora do alinhamento de 64 KiB | `ERROR_MAPPED_ALIGNMENT` |
| View de escrita de uma seção somente leitura | `ERROR_ACCESS_DENIED` |
| Seção pagefile de tamanho 0 | `ERROR_INVALID_PARAMETER` |
| Arquivo vazio sem tamanho | `ERROR_FILE_INVALID` |

## Registro

O motor do registro ([registry.c](../src/wbcore/registry.c)) roda dentro do servidor, e só ele lê e grava `system.reg`/`user.reg`. Nos processos, os serviços `Nt*Key` ([registry_client.c](../src/wbcore/registry_client.c)) viram uma chamada `WBS_REG` cada:
- O handle de chave do processo guarda o handle correspondente no servidor.
- Os nomes e os dados vão no payload da mensagem.
- A resposta traz o buffer de saída pronto, no formato `KEY_*_INFORMATION`, que é copiado direto para o chamador.

Uma escrita aparece na hora em todos os processos. Os hives vão para o disco no `RegFlushKey`, quando um cliente desconecta e quando o servidor encerra. Acabou o "último processo a sair vence".

## Named pipes

`\\.\pipe\nome` vira `\??\pipe\nome` (também aceito como `\Device\NamedPipe\nome`). Os nomes não diferenciam maiúsculas.

```
pipe server                      wbserver                         cliente
CreateNamedPipe ─ PIPE_CREATE ─►  socketpair: guarda uma ponta
                ◄───────────────  devolve a outra (fd)
ConnectNamedPipe: futex na                                        CreateFile(\\.\pipe\nome)
geração da instância       ◄───  entrega a ponta guardada  ◄──── PIPE_OPEN
ReadFile/WriteFile  ◄═══════════ socket direto, sem o servidor ══════════►  ReadFile/WriteFile
```

- **Tipos:** pipe de bytes usa `SOCK_STREAM`; pipe de mensagens usa `SOCK_SEQPACKET`, que preserva os limites de cada mensagem.
- **Leitura parcial:** uma mensagem maior que o buffer de leitura fica guardada no handle e sai nas próximas leituras. No modo de leitura de mensagem, a leitura parcial dá `ERROR_MORE_DATA`, como no Windows.
- **Conexão:** se o cliente conectar antes do `ConnectNamedPipe`, ele devolve `ERROR_PIPE_CONNECTED`. `DisconnectNamedPipe` troca o socketpair mantendo o mesmo número de fd. Com `OVERLAPPED`, o `ConnectNamedPipe` devolve `ERROR_IO_PENDING`, zera o evento e uma thread do host espera o cliente; na conexão ela preenche o `OVERLAPPED`, sinaliza o evento e posta na porta de completion associada (o Studio escuta assim o pipe do handler de crash).
- **Leitura e escrita overlapped (fase 10):** num handle aberto sem `FILE_SYNCHRONOUS_IO_*`, `ReadFile`/`WriteFile` tentam sem bloquear e, se não dá, pendem: a operação entra numa fila por handle e um reactor `epoll` do processo (`EPOLLONESHOT` num `dup` do fd) termina quando o socket fica pronto, preenche o `IO_STATUS_BLOCK`, sinaliza o evento e posta na porta de completion. Leitura de zero bytes pende até haver dados (o libuv e o Mojo esperam assim). `CancelIo`/`CancelIoEx` e o fechamento do último handle terminam as pendentes com `STATUS_CANCELLED`, e `DisconnectNamedPipe` também.
- **`ReadFileEx`/`WriteFileEx`:** a rotina de conclusão vira uma APC de usuário da thread que fez o I/O (`NtReadFile`/`NtWriteFile` com `ApcRoutine`, em pipes e arquivos comuns) e roda na próxima espera alertável, também quando o I/O termina na hora, como no Windows. O `QLocalSocket` do Qt 5 lê assim: é por onde o Studio que abriu o login recebe o código do navegador (`tests/pipe_apc.c`).
- **Implementados:** `WaitNamedPipe`, `PeekNamedPipe`, `SetNamedPipeHandleState`, `TransactNamedPipe` e `CallNamedPipe`.
- **Ciclo de vida:** a instância vive enquanto o pipe server mantiver o handle aberto (ou estiver vivo). Quando a última instância fecha, o nome some.

| Situação | Erro |
|---|---|
| Limite de instâncias atingido, ou todas ocupadas | `ERROR_PIPE_BUSY` |
| `FILE_FLAG_FIRST_PIPE_INSTANCE` com um nome já usado | `ERROR_ACCESS_DENIED` |
| Ler ou escrever antes de um cliente conectar | `ERROR_PIPE_LISTENING` |
| O outro lado fechou | `ERROR_BROKEN_PIPE` |
| Nome inexistente | `ERROR_FILE_NOT_FOUND` |

## Herança de handles

`CreateProcess` com `bInheritHandles` passa ao filho os handles marcados como herdáveis, nos **mesmos valores**. Detalhes em [processes.md](processes.md#herança-de-handles-fase-9b). Para o servidor isso são duas operações:

- `WBS_GIVE` (criador): mais uma referência do objeto fica guardada no servidor sob um token aleatório de 64 bits, escrito nos dados de início do filho.
- `WBS_TAKE` (filho): a referência guardada passa a ser do filho. Tokens nunca reclamados (filho que morreu antes) saem do mais velho para o mais novo, até 4096.

Eventos, mutexes e semáforos sem nome viram objetos do servidor sem nome (`WBS_F_ANON`) quando um filho os herda, para os dois processos verem o mesmo estado.

## Janelas

- `WBS_WIN_SLOT`: o slot de HWND do cliente (1..65535), livre de novo quando ele desconecta.
- `WBS_WIN_PUBLISH` / `WBS_WIN_REMOVE` / `WBS_WIN_QUERY`: memfd dos pixels de um top-level, por HWND.
- `WBS_WIN_NOTIFY`: com fd, registra o eventfd do cliente; sem fd, devolve o eventfd do dono de um HWND.

Detalhes em [gui.md](gui.md#janelas-de-outro-processo-fase-10).

## Protocolo

Definido em [src/wbcore/server.h](../src/wbcore/server.h). Cada mensagem tem um cabeçalho fixo e, opcionalmente, um payload e um descritor. Payloads acima de 64 KiB viajam num `memfd` anexado, até 16 MiB.

O servidor ([server.c](../src/wbcore/server.c)) é uma única thread com `poll`, sem locks. O lado cliente fica em [server_client.c](../src/wbcore/server_client.c).

## Ainda falta

- Cancelar um `ConnectNamedPipe` pendente ao fechar o handle, `PIPE_NOWAIT`, quotas, impersonation, `GetNamedPipeInfo`.
- Jobs com nome entre processos, `OpenProcess` por PID; herança de threads, sockets, chaves de registro, portas de completion, timers e seções de imagem.
- Notificação de mudança no registro (`RegNotifyChangeKeyValue`).
- Seções de imagem com nome, `NtQuerySection`, `NtExtendSection`, `SEC_RESERVE` com commit parcial.
- Mutex abandonado por thread: só para mutex local (o com nome no servidor ainda só abandona quando o processo morre).
