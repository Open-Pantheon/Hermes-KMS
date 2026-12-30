# Hermes-KMS — Pesquisa técnica e estratégia de evolução

> **Hermes-KMS — A universal, high-performance virtual display infrastructure for Linux.**

Pesquisa iniciada em 15 de dezembro de 2026 e atualizada em 22 de dezembro de 2026.

**Escopo:** pesquisa comparativa, arquitetura, interoperabilidade, segurança, desempenho, gerenciamento de monitores virtuais e roadmap.

**Repositório:** [Open-Pantheon/Hermes-KMS](https://github.com/Open-Pantheon/Hermes-KMS)

## Sumário

1. [Objetivo e estado atual](#1-objetivo-e-estado-atual)
2. [Drivers e projetos concorrentes](#2-drivers-e-projetos-concorrentes)
    - [Relatos de usuários e testes no Hermes](#26-relatos-de-usuários-e-testes-no-hermes)
3. [Drivers e subsistemas complementares](#3-drivers-e-subsistemas-complementares)
4. [Melhorias técnicas](#4-melhorias-técnicas)
5. [Gerenciamento completo de monitores](#5-gerenciamento-completo-de-monitores)
6. [HDR e gerenciamento de cores](#6-hdr-e-gerenciamento-de-cores)
7. [Segurança e isolamento](#7-segurança-e-isolamento)
8. [DRM Writeback](#8-drm-writeback)
9. [Biblioteca e daemon](#9-biblioteca-e-daemon)
10. [Desempenho e benchmarks](#10-desempenho-e-benchmarks)
11. [Infraestrutura de testes](#11-infraestrutura-de-testes)
12. [Organização interna](#12-organização-interna)
13. [Estabilização e upstream](#13-estabilização-e-upstream)
14. [Roadmap e backlog](#14-roadmap-e-backlog)
    - [Progresso](#141-backlog-inicial-de-implementação)
    - [Próximo item local](#142-próximo-item-recomendado)
15. [Fora do escopo](#15-fora-do-escopo)
16. [Referências](#16-referências)
17. [Conclusão e limitações](#17-conclusão-e-limitações)

## 1. Objetivo e estado atual

O objetivo é maior do que substituir o EVDI dentro do Hermes: tornar o Hermes-KMS uma infraestrutura de referência no Linux para criação, gerenciamento e captura de monitores virtuais de alto desempenho, independentemente do compositor, GPU ou aplicação consumidora.

Casos de uso:

- Game streaming, incluindo Sunshine, Apollo e Hermes.
- Desktops remotos e VDI.
- Sessões gráficas independentes e simultâneas.
- Tablets e notebooks como monitores secundários.
- Máquinas headless.
- Cloud gaming.
- Automação e testes de aplicações gráficas.
- Captura de vídeo e integração com OBS.
- Ambientes multiseat.

O streaming é um dos principais casos de uso, mas não deve definir os limites do driver.

### 1.1. Estado observado no repositório

A documentação da release v0.4.1 descreve a UAPI v14, enquanto o cabeçalho consultado na branch `main` já define UAPI v15, com suporte à seleção de saídas exclusivamente SDR. O código do módulo ainda declara a versão 0.4.1. A documentação da release e a branch de desenvolvimento não devem ser confundidas.

| Funcionalidade | Estado observado |
|---|---|
| DRM/KMS atômico | Implementado |
| Criação dinâmica de cards via configfs | Implementado |
| Múltiplos monitores por card | Até 8 |
| Cards com DRM master independente | Implementado |
| Exportação DMA-BUF | Implementado |
| Zero-copy com VAAPI | Validado em configuração específica, linear XRGB8888 |
| Zero-copy com NVIDIA | Experimental, não validado como caminho completo |
| HDR10 e scanout de 10 bits | Implementado, validação parcial |
| Metadados HDR associados ao frame | Implementado |
| Saída exclusivamente SDR | Introduzida na UAPI v15 da main |
| Cursor independente | Implementado |
| Damage tracking | Implementado; até 16 regiões na branch de desenvolvimento |
| Sincronização por producer fence | Implementado |
| Controle de acesso por sessão | Implementado |
| Rotação e revogação de tokens | Implementado |
| VBlank por software | Implementado |
| Modificadores DMA-BUF | Implementado |
| DRM Writeback | Opcional na branch de desenvolvimento, desativado por padrão |
| Integração nativa com todos os compositores | Incompleta |
| Pacotes Arch, Debian, Ubuntu e Fedora | Implementado |

Fontes primárias do projeto: [driver](https://github.com/Open-Pantheon/Hermes-KMS/blob/main/kernel/hermes-kms/hermes_kms.c), [UAPI](https://github.com/Open-Pantheon/Hermes-KMS/blob/main/include/uapi/drm/hermes_kms_drm.h), [README](https://github.com/Open-Pantheon/Hermes-KMS/blob/main/README.md), [roadmap](https://github.com/Open-Pantheon/Hermes-KMS/blob/main/docs/roadmap.md), [arquitetura](https://github.com/Open-Pantheon/Hermes-KMS/blob/main/docs/driver-design.md), [changelog](https://github.com/Open-Pantheon/Hermes-KMS/blob/main/CHANGELOG.md).

A arquitetura existente não precisa ser reinventada. A prioridade é amadurecê-la, reduzir dependências de soluções específicas de compositores e ampliar a interoperabilidade.

## 2. Drivers e projetos concorrentes

| Projeto | Relevância | Referência |
|---|---|---|
| EVDI | Concorrente direto; referência em API de monitores virtuais | [DisplayLink/evdi](https://github.com/DisplayLink/evdi) |
| VKMS | Concorrente técnico; referência DRM/KMS virtual upstream | [Linux VKMS](https://github.com/torvalds/linux/tree/master/drivers/gpu/drm/vkms) |
| Vibeshine DRM / libvirtualdisplay | Backend virtual de game streaming e gerenciamento | [libvirtualdisplay](https://github.com/Nonary/libvirtualdisplay) |
| Monitorize-VKMS | Gerenciamento de monitores e integração com desktop | [monitorize-vkms](https://github.com/vinnavannewton/monitorize-vkms) |
| Virtual Display Driver / IddCx | Referência de funcionalidades e UX em outra plataforma | [Virtual Display Driver](https://github.com/VirtualDrivers/Virtual-Display-Driver) |

### 2.1. EVDI — Extensible Virtual Display Interface

O EVDI permite que uma aplicação em userspace controle um monitor virtual e receba atualizações de imagem. Oferece a biblioteca C `libevdi` e bindings Python `pyevdi`.

```mermaid
flowchart TD
    A[Compositor] --> B[EVDI DRM/KMS]
    B --> C[Grab Pixels — cópia]
    C --> D[libevdi / aplicação]
    D --> E[Processamento / encoder / display]
```

A API tradicional utiliza `evdi_request_update()` e `evdi_grab_pixels()`, com regiões modificadas e notificações assíncronas de modo, cursor, DPMS e DDC/CI.

| Recurso | Aplicação no Hermes-KMS |
|---|---|
| libevdi | Biblioteca oficial de integração |
| pyevdi | Bindings Python |
| Notificações assíncronas | Integração com poll/epoll |
| EDID fornecido pelo consumidor | EDID personalizado |
| Múltiplos dirty rectangles | Damage tracking granular |
| DDC/CI | Simulação opcional de controles de monitor |
| API de alto nível | Menor necessidade de manipular ioctls diretamente |

O Hermes-KMS possui uma vantagem arquitetural no caminho de captura: exporta o framebuffer sem realizar cópia de pixels dentro do driver. O EVDI, porém, é uma referência importante de simplicidade para integração externa.

Fontes: [repositório EVDI](https://github.com/DisplayLink/evdi), [libevdi](https://github.com/DisplayLink/evdi/tree/main/library).

### 2.2. VKMS — Virtual Kernel Modesetting

O VKMS integra o Linux upstream e é voltado principalmente a testes DRM/KMS e ambientes headless. É a principal referência para qualidade de código de kernel. Sua implementação possui infraestrutura de CRC, writeback e configuração de topologia virtual via configfs nas versões que suportam esse recurso.

O que aproveitar:

- Reutilização máxima dos helpers DRM.
- Configuração granular de connectors, encoders, CRTCs e planes.
- DRM writeback connector.
- CRC para verificação de frames.
- Testes KUnit e IGT.
- Simulação de diferentes capacidades de hardware.
- Gerenciamento de estados atômicos e ciclo de vida de objetos DRM.
- Acompanhamento das mudanças internas do kernel.

Evitar importar a composição de pixels por software do VKMS para o caminho principal de captura. Ela pode ser útil como backend opcional de testes ou fallback, sem comprometer a arquitetura de exportação direta.

Fontes: [documentação VKMS](https://docs.kernel.org/gpu/vkms.html), [código](https://github.com/torvalds/linux/tree/master/drivers/gpu/drm/vkms).

### 2.3. Vibeshine DRM e libvirtualdisplay

É um concorrente especialmente relevante para game streaming. A proposta descrita pelo projeto combina backend DRM derivado do VKMS, biblioteca C++ e infraestrutura de gerenciamento, com monitores temporários e permanentes, identidade persistente, leases, HDR e broker privilegiado para controle de conectores Linux. A captura de frames residentes na GPU é um objetivo anunciado; não equivale a validação independente de todas as combinações de hardware.

Uma distinção arquitetural interessante:

| Identificador | Responsabilidade |
|---|---|
| DisplayId | Identidade persistente do monitor |
| LeaseId | Identidade temporária de sua utilização |

O monitor pode preservar a identidade enquanto sessões são abertas e encerradas. O Hermes-KMS já possui identidade EDID e mecanismos de sessão; convém formalizar a separação na API de gerenciamento.

O que aproveitar:

- Broker centralizado de gerenciamento.
- Monitores temporários e permanentes.
- Identidade independente da sessão.
- Perfis de monitores.
- Biblioteca de alto nível.
- Diagnóstico de instalação e funcionamento.
- Integração externa sem exigir privilégios administrativos para cada operação.

O diferencial do Hermes-KMS deve ser a independência de qualquer servidor de streaming específico.

Fonte: [Nonary/libvirtualdisplay](https://github.com/Nonary/libvirtualdisplay).

### 2.4. Monitorize-VKMS

O ecossistema Monitorize combina monitores virtuais dos compositores com um módulo derivado do VKMS e recursos de streaming. Sua principal lição é a experiência de gerenciamento.

O usuário deve conseguir criar o monitor, escolher resolução, posicioná-lo, definir escala e orientação, salvar a configuração, reconectar e remover sem prejudicar o desktop existente. Grande parte disso pertence a userspace, através de adaptadores para compositores.

Fonte: [Monitorize-VKMS](https://github.com/vinnavannewton/monitorize-vkms).

### 2.5. Windows Virtual Display Driver e Microsoft IddCx

O modelo Indirect Display Driver do Windows oferece abstrações para adaptadores, monitores e swapchains. É uma referência de funcionalidades esperadas, não uma arquitetura que possa ser portada diretamente ao Linux.

| Recurso | Prioridade sugerida |
|---|---|
| Refresh fracionário | Alta |
| EDID totalmente personalizável | Alta |
| Perfis permanentes | Alta |
| Identidade estável | Alta |
| Controle dinâmico | Alta |
| HDR de 12 bits | Baixa |
| Cursor separado | Já implementado no Hermes-KMS |
| Gerenciamento por IPC | Alta |
| Interface gráfica | Média |
| ARM64 | Alta |

O projeto Linux Virtual Display Driver da mesma organização é documentado como aplicação GTK3 baseada em XRandR, não um driver DRM/KMS equivalente. Vale estudá-lo pela experiência de gerenciamento.

Fontes: [Microsoft IddCx](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/indirect-display-driver-model-overview), [Windows Virtual Display Driver](https://github.com/VirtualDrivers/Virtual-Display-Driver), [Linux Virtual Display Driver](https://github.com/VirtualDrivers/Linux-Virtual-Display-Driver).

### 2.6. Relatos de usuários e testes no Hermes

Os relatos abaixo orientaram os testes de 22 de dezembro de 2026. A amostra é qualitativa.
Cada relato envolve também compositor, aplicação ou hardware. O mesmo sintoma em dois
sistemas pode ter causas diferentes.

| Relato | O que verificar no Hermes |
|---|---|
| [Sunshine #5209](https://github.com/LizardByte/Sunshine/issues/5209) relata falha na seleção da tela após inatividade. | Distinguir uma saída conectada em repouso de uma sessão encerrada. Verificar se o mesmo consumidor volta a capturar após a tela acordar. |
| [EVDI #527](https://github.com/DisplayLink/evdi/issues/527) relata cintilação e problemas com o ponteiro no Wayland. No [teste com VKMS, Plasma e KRFB](https://discuss.kde.org/t/experiment-virtual-kms-vkms-krfb/44999), o ponteiro e as janelas paravam de atualizar. | Conferir os eventos de quadro e cursor separadamente, a composição do canal alfa e a primeira imagem após o repouso. A configuração do KWin com uma GPU de renderização separada ainda requer teste em hardware. |
| [EVDI #522](https://github.com/DisplayLink/evdi/issues/522) relata consumo de CPU pelo processo DisplayLink sem monitor conectado. | Medir se o temporizador continua disparando com a saída apagada e se o OBS solicita repetidamente um quadro ausente. Esses contadores medem trabalho desnecessário, não a porcentagem de CPU. |
| [EVDI #530](https://github.com/DisplayLink/evdi/issues/530) relata uma saída sem imagem por divergência entre os tamanhos esperado e recebido do EDID. | O Hermes gera seu próprio EDID. O teste [check-edid-conformity.sh](../scripts/check-edid-conformity.sh) verifica as variantes com e sem extensão CTA usando um decodificador independente. |
| [Linux Virtual Display Driver #5](https://github.com/VirtualDrivers/Linux-Virtual-Display-Driver/issues/5) relata a desativação da tela física após a configuração da NVIDIA. | Manter a política da tela física no compositor. O teste com duas saídas do Hermes confirma que uma continua apresentando quadros enquanto a outra dorme. A combinação com uma tela física ainda precisa de validação. |
| [Sunshine #5266](https://github.com/SunshineStream/Sunshine/issues/5266) pede resolução e frequência independentes do monitor físico. | O Hermes já aceita modos por saída com precisão de milihertz via `SET_OUTPUT`. Conferir o modo ativo em `GET_STATUS` após a escolha do compositor. |

**Falhas reproduzidas e corrigidas.** Ao apagar a saída por DPMS, o DRM conserva os
planos para reativação. O Hermes voltava a publicar os buffers durante o mesmo
commit que os retirava da captura. A saída ainda aparecia ativa e a primeira
captura ao acordar podia indicar uma área de atualização vazia. Agora o driver
só publica planos de um CRTC ativo. Ao acordar, o consumidor recebe um quadro
completo e recupera a posição do cursor na mesma sessão.

O teste [events](../tests/events.c) verifica os dois monitores e os contadores
de vblank. O teste [obs-source](../tests/obs-source.c) verifica se a fonte
consome a notificação de tela apagada uma única vez e volta a exibir a imagem.
O teste [writeback](../tests/writeback.c) compara pixels inclusive nas bordas do
cursor. Estes testes exercitam o desligamento da saída pelo compositor. A
suspensão do sistema inteiro e a retomada da GPU são cenários separados.

Nas VMs com Linux 6.18 e 7.3, o contador de vblank da saída apagada ficou
estável enquanto a outra apresentou seis quadros. Com libobs no Linux 7.3,
cinco consultas consecutivas não geraram novas tentativas de adquirir o
quadro ausente. Ao reativar a tela, a diferença máxima entre o padrão de
referência e a saída do OBS foi de uma unidade de código por canal.

## 3. Drivers e subsistemas complementares

| Driver ou projeto | O que estudar |
|---|---|
| AMDGPU | Virtual display, VBlank, VRR e buffers |
| Intel i915 / Xe | Sincronização, atomic commits e memória |
| NVIDIA Nova | Segurança, organização e abstrações Rust |
| NVIDIA DRM | Interoperabilidade GBM e DMA-BUF |
| VirtIO-GPU | Recursos compartilhados e múltiplos scanouts |
| QXL | Backpressure e recuperação de consumidores |
| GUD | Damage tracking e regiões |
| VC4 / V3D | Separação entre display controller e render GPU |
| Rockchip DRM / Panfrost | Renderização e display independentes |
| Qualcomm MSM / DPU | Writeback e pipelines |
| PipeWire | Negociação de buffers e sincronização bidirecional |
| Gamescope | Vulkan e frame pacing |

### 3.1. AMDGPU Virtual Display

O AMDGPU implementa virtual display com CRTCs e VBlank virtuais. A referência principal é [`dce_virtual.c`](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/amd/amdgpu/dce_virtual.c).

Sua vantagem é que o monitor virtual pertence à GPU responsável pela renderização. O Hermes-KMS é um dispositivo independente que recebe buffers de outra GPU. Isso deve ser tratado como um problema de interoperabilidade, não como justificativa para transformá-lo em driver de renderização.

### 3.2. VC4, V3D e Mesa KMSRO

Em vários sistemas ARM, o controlador de vídeo e a GPU de renderização são dispositivos diferentes. O KMSRO do Mesa trabalha com cenários em que um dispositivo é responsável pelo display e outro pela renderização.

```mermaid
flowchart LR
    C[Compositor] --> G[GPU real / renderização]
    G -->|DMA-BUF / PRIME| H[Hermes-KMS / display controller]
    C --> H
```

Investigar [Mesa](https://gitlab.freedesktop.org/mesa/mesa), [KWin](https://invent.kde.org/plasma/kwin), [VC4](https://github.com/torvalds/linux/tree/master/drivers/gpu/drm/vc4), [V3D](https://github.com/torvalds/linux/tree/master/drivers/gpu/drm/v3d), [Panfrost](https://github.com/torvalds/linux/tree/master/drivers/gpu/drm/panfrost) e [Rockchip DRM](https://github.com/torvalds/linux/tree/master/drivers/gpu/drm/rockchip).

A meta é ser um display controller legítimo, sem fingir possuir uma GPU. O KMSRO é uma linha de investigação, não uma solução já comprovada para o Hermes-KMS.

### 3.3. VirtIO-GPU

Oferece múltiplos scanouts, compartilhamento de recursos e diferentes backends de renderização. Resource blobs e contextos DRM nativos são referências para gerenciamento de memória.

Aproveitar identidades estáveis, separação entre configuração e submissão, gerenciamento de recursos compartilhados, fences, negociação de capacidades e recuperação após suspensão ou falha. Não implementar virtualização completa de GPU no Hermes-KMS.

Fontes: [VirtIO-GPU no Linux](https://github.com/torvalds/linux/tree/master/drivers/gpu/drm/virtio), [especificação VirtIO](https://docs.oasis-open.org/virtio/virtio/v1.3/virtio-v1.3.html).

### 3.4. NVIDIA Nova

O Nova é um projeto de drivers NVIDIA em Rust, dividido entre nova-core e nova-drm, voltado a GPUs compatíveis com GSP. É interessante pela organização, segurança de memória e abstrações.

Não reescrever o Hermes-KMS em Rust agora: isso aumenta a dificuldade de compatibilidade com kernels e distribuições e exige revalidar código funcional. Rust pode ser utilizado no daemon ou SDK de userspace.

Fonte: [documentação Nova](https://docs.kernel.org/gpu/nova/index.html).

## 4. Melhorias técnicas

### 4.0. Impacto estratégico

Os valores são avaliações qualitativas de prioridade, não resultados de benchmark.

| Melhoria | Impacto sugerido (0–100) | Prioridade |
|---|---:|---|
| Compatibilidade nativa com compositores | 100 | Crítica |
| Sincronização e lifetime de buffers | 100 | Crítica |
| Segurança e isolamento | 100 | Crítica |
| Zero-copy NVIDIA | 95 | Crítica |
| Testes e validação automatizada | 95 | Crítica |
| API e biblioteca de gerenciamento | 90 | Alta |
| Identidade e monitores persistentes | 85 | Alta |
| HDR e gerenciamento de cores | 85 | Alta |
| Frame pacing e refresh fracionário | 80 | Alta |
| DRM Writeback | 65 | Média |
| Interface gráfica | 50 | Média |
| Reescrita em Rust | 15 | Baixa |

### 4.1. Compatibilidade nativa com compositores — P0

O Gamescope consegue alocar buffers na GPU real e importá-los no Hermes-KMS, inclusive em 10 bits na configuração documentada. Já o KWin precisa do GPU pairing via `LD_PRELOAD` para evitar o caminho de software ou cópia CPU de 8 bits. Determinadas formas de execução copiam o binário do KWin sem file capabilities, perdendo a elevação de prioridade de agendamento.

```mermaid
flowchart TD
    subgraph Atual
        A[KWin] --> B[LD_PRELOAD] --> C[GPU pairing] --> D[Hermes-KMS]
    end
    subgraph Desejado
        E[KWin] --> F[GPU real / GBM] -->|DMA-BUF / PRIME| G[Hermes-KMS]
    end
```

A [investigação do KWin](kwin-gpu-pairing.md) confirmou que o KWin 6.8 e o `master` consultado excluem a GPU PCI do pareamento com a placa Hermes. A proposta é testar a alocação do buffer do plano primário na GPU que renderiza a saída e manter o caminho anterior se o teste atômico falhar. A enumeração de várias placas Hermes pela libdrm é um problema separado. O suporte nativo continua pendente.

| Compositor | Objetivo |
|---|---|
| KWin | Suporte nativo sem preload |
| Mutter/GNOME | Zero-copy e HDR validados |
| Gamescope | Consolidar suporte existente |
| Weston | Referência DRM |
| Hyprland/Aquamarine | Suporte em hardware real |
| Sway/wlroots | Renderização por GPU validada |
| COSMIC | Compatibilidade e gerenciamento dinâmico |
| Xorg | Compatibilidade tradicional e headless |

Fonte: [documentação de compositores do Hermes-KMS](https://github.com/Open-Pantheon/Hermes-KMS/blob/main/docs/compositors.md).

### 4.2. Sincronização bidirecional e lifetime de buffers — P0

A exportação de producer fences via sync_file informa quando a renderização termina. A outra direção é igualmente importante: quando o consumidor terminou de utilizar o buffer.

```mermaid
sequenceDiagram
    participant G as GPU / compositor
    participant H as Hermes-KMS
    participant E as Encoder / consumidor
    G->>H: Frame + producer fence
    H->>E: Acquire buffer + fence
    E->>E: Aguardar fence e consumir
    E-->>H: Release fence
    H-->>G: Contrato de reutilização respeitado
    G->>G: Reutilizar buffer quando seguro
```

Referências: [PipeWire DMA-BUF](https://docs.pipewire.org/devel/page_dma_buf.html), [Wayland linux-drm-syncobj-v1](https://wayland.app/protocols/linux-drm-syncobj-v1), [DMA-BUF](https://docs.kernel.org/driver-api/dma-buf.html).

#### Protótipo de liberação limitada

**Implementado na árvore local em 15/12/2026, UAPI v18.** O diagrama acima mostra o objetivo de sincronização por fence. O [protótipo atual](buffer-lifetime.md#bounded-release-in-uapi-v18) aceita uma confirmação síncrona. O consumidor solicita `HERMES_KMS_FRAME_REQUEST_HOLD` com o DMA-BUF em `ACQUIRE_FRAME` ou `ACQUIRE_FRAME2`. Depois de terminar a leitura, envia `RELEASE_FRAME` com a sequência e o identificador da aquisição pelo mesmo descritor DRM. Se houver erro ou `EXPIRED`, descarta o resultado.

O driver pode adiar o flip que substitui o buffer por um VBlank adicional, compartilhado por todos os leitores. Permite uma retenção por arquivo DRM e até 32 por saída. Fechamento, revogação, troca de vínculo e desligamento cancelam as retenções correspondentes. O mecanismo pressupõe que o produtor espere a conclusão do flip para reutilizar o buffer. Escrita no próprio buffer em exibição, uso simultâneo em outra saída e cursor ficam fora dessa garantia.

**Medição em VM.** O [benchmark](../scripts/vm-capture-bench.sh) com `--release-matrix --seconds 3` simulou leituras de 20 ms em 1920×1080, Linux 7.3.5 e quatro vCPUs. A tabela mostra 150 leituras por configuração. O p99 mede o tempo da submissão do flip até o produtor receber o evento.

| Hz | Buffers | Sobrescritas sem → com retenção | Expirações com retenção | p99 do flip sem → com retenção |
|---:|---:|---:|---:|---:|
| 59,940 | 2 | 30 → 0 | 0 | 16,71 → 33,40 ms |
| 59,940 | 3 | 0 → 0 | 0 | 16,71 → 33,39 ms |
| 119,880 | 2 | 150 → 60 | 63 | 8,37 → 16,71 ms |
| 119,880 | 3 | 60 → 0 | 62 | 8,36 → 16,71 ms |

Todas as sobrescritas observadas com retenção foram sinalizadas. Uma expiração indica risco de reutilização. A 119,880 Hz com três buffers, 62 resultados precisariam ser descartados mesmo sem alteração no marcador. A 59,940 Hz com três buffers, a captura comum já evitou sobrescritas e teve menor latência. Com leituras de 60 ms e dois buffers a 59,940 Hz, houve 50 expirações em 51 leituras e o produtor completou 131 flips em três segundos.

Os testes de isolamento passaram com Linux 7.3.5 e com o temporizador alternativo do Hermes no 6.18.60, inclusive com revogação concorrente e remoção via configfs. Um cliente de captura compilado com o cabeçalho v17 funcionou no módulo v18. Faltam medir a leitura real no KWin com AMD, comparar uma cópia antecipada em superfície própria e investigar a importação de release fences de GPU. A retenção permanece opcional.

### 4.3. Zero-copy universal, incluindo NVIDIA — P0

Distinguir três objetivos:

1. **Zero CPU readback:** não copiar pixels pela CPU; conversão ou cópia GPU pode existir.
2. **GPU-resident pipeline:** captura, conversão e encoding utilizam memória acessível pela GPU.
3. **Direct buffer consumption:** o consumidor importa e usa diretamente o buffer original, sem cópias intermediárias quando formato e hardware permitem.

O repositório já possui experimentos de GEM, EGL/CUDA, contiguidade e huge pages. Concentrar a pesquisa em GPU-first allocation:

1. Alocar framebuffer na GPU de renderização.
2. Exportar via DMA-BUF.
3. Importar no Hermes-KMS.
4. Rastrear estado e fences.
5. Permitir importação pelo consumidor na mesma GPU quando possível.
6. Usar conversão por GPU quando o formato não puder ser consumido diretamente.

Uma interseção válida de formatos e modificadores não garante importação correta: stride, alinhamento, organização da memória e restrições do driver também importam.

| GPU | Backend | Objetivo |
|---|---|---|
| AMD | VAAPI | Zero CPU readback |
| AMD | AMF | Importação GPU validada |
| Intel | VAAPI | Zero CPU readback |
| Intel | QSV | Integração via surfaces |
| NVIDIA | NVENC + EGL/CUDA | Zero CPU readback |
| ARM | V4L2 / VAAPI, quando disponível | GPU-resident |
| Software | CPU | Fallback funcional |

NVENC, AMF e VAAPI pertencem a userspace, não ao módulo de kernel. Manter fallback NVIDIA até validar conteúdo integral, sincronização, reutilização e teardown em hardware real.

Fontes: [experimentos NVIDIA](https://github.com/Open-Pantheon/Hermes-KMS/tree/experimental/nvidia-zero-copy), [guia EGL](https://github.com/Open-Pantheon/Hermes-KMS/blob/main/tools/hermes-egl-import-check/README.md), [DMA-BUF exchange](https://docs.kernel.org/userspace-api/dma-buf-alloc-exchange.html).

### 4.4. Negociação avançada de formatos e modificadores

A interseção desejada é:

```
M_compatível = M_GPU ∩ M_KMS ∩ M_consumidor
```

Cada conjunto representa pares formato/modifier. Considerar GPU selecionada, encoder, compositor, profundidade de cor, modifiers, stride, planes e importação de memória externa.

| Preferência | Caminho |
|---:|---|
| 1 | Buffer GPU nativo diretamente importável |
| 2 | Buffer com modifier compartilhado |
| 3 | Buffer linear GPU-resident |
| 4 | Conversão ou blit na GPU |
| 5 | Cópia CPU como fallback |

A negociação pertence principalmente a userspace. O kernel anuncia e valida as capacidades que efetivamente suporta, sem regras específicas de fabricantes no núcleo.

### 4.5. Captura assíncrona e event loops

O driver possui WAIT_FRAME e WAIT_UPDATE, com espera por ioctl e wait queues. As file operations utilizam drm_poll. Investigar eventos privados DRM, eventfd, descritor dedicado ou operação combinada de espera e aquisição.

Eventos conceituais:

```text
FRAME_READY
CURSOR_UPDATED
OUTPUT_CONNECTED
OUTPUT_DISCONNECTED
MODE_CHANGED
COLOR_CHANGED
SESSION_REVOKED
DEVICE_REMOVED
```

Permitir que um event loop monitore vários monitores sem thread bloqueada por saída. Definir semântica de coalescimento, sequências e overflow, sem perder notificações de revogação ou remoção.

### 4.6. Frame pacing, refresh fracionário e VRR

O driver possui VBlank por software, métricas de overrun e caminhos de temporização adequados aos helpers disponíveis no kernel.

| Refresh | Intervalo teórico | Espera média idealizada por VBlank |
|---:|---:|---:|
| 30 Hz | 33,333 ms | 16,667 ms |
| 60 Hz | 16,667 ms | 8,333 ms |
| 120 Hz | 8,333 ms | 4,167 ms |
| 144 Hz | 6,944 ms | 3,472 ms |
| 240 Hz | 4,167 ms | 2,083 ms |
| 500 Hz | 2,000 ms | 1,000 ms |
| 1000 Hz | 1,000 ms | 0,500 ms |

Fórmulas para refresh fixo:

```text
intervalo_ms = 1000 / refresh_hz
espera_média_idealizada_ms = 500 / refresh_hz
```

A espera média pressupõe chegadas uniformes em relação ao VBlank; não representa latência real de captura, renderização ou streaming.

#### Precisão do modo preferido

O [Vibeshine](https://github.com/Nonary/libvirtualdisplay/blob/77d461d2fc842e62b294c29e5cbf22d755ddbd62/linux/vibeshine-drm/vibeshine_drm_mode.h#L38-L48) recebe a frequência em milihertz e arredonda o clock de pixels no final. O Hermes usa os tempos de sincronização do CVT. Em `d8686e8`, `hermes_kms_exact_cvt_mode()` recalcula o clock somente quando o CVT altera a largura visível. Para 1920 pixels, o retorno antecipado preserva o desvio do CVT. O [DRM calcula a duração do frame](https://github.com/torvalds/linux/blob/741be8d29b7ed4f9410ff8e70589e93b816f150a/drivers/gpu/drm/drm_vblank.c#L635-L673) usando os totais horizontal e vertical e o clock.

**Experimento de 15/12/2026.** Comparei duas compilações isoladas de `d8686e8` em virtme-ng, Linux 7.3.5-2-cachyos, quatro vCPUs, 1920×1080 e 240 esperas de VBlank por taxa. O protótipo preservou os totais do CVT e calculou sempre `clock_kHz = arredondar(htotal × vtotal × Hz / 1000)`. A tabela separa a taxa calculada a partir do modo DRM da frequência observada pelo [medidor de VBlank](../tests/hermes-vblank-meter.c).

| Pedido | Modo original | Modo do protótipo | VBlank medido, original → protótipo |
|---:|---:|---:|---:|
| 60 Hz | 59,999584 Hz | 59,999931 Hz | 60,00 → 60,00 Hz |
| 120 Hz | 119,964881 Hz | 119,999935 Hz | 119,96 → 120,00 Hz |
| 144 Hz | 143,905265 Hz | 144,000020 Hz | 143,91 → 144,00 Hz |
| 165 Hz | 164,883216 Hz | 165,000013 Hz | 164,88 → 165,00 Hz |
| 240 Hz | 239,976566 Hz | 239,999976 Hz | 239,97 → 240,00 Hz |

Nenhuma das duas séries registrou VBlanks perdidos ou overruns. O teste anterior tolerava 5% de desvio e aprovava ambas. Uma verificação separada do clock esperado em kHz detectou o problema a 60, 120 e 144 Hz no original e passou nos três casos com o protótipo. Também passaram `configfs`, `hdr-capture`, `multi-device` e `multi-compositor`. O resultado demonstra a precisão da frequência anunciada. Ainda falta medir a cadência entregue por um compositor real e pelo encoder.

**Integrado na árvore local em 15/12/2026.** O [driver](../kernel/hermes-kms/hermes_kms_connector.c) agora recalcula o clock para todas as larguras. O [teste de regressão](../scripts/vm-pacing-test.sh) verifica a resolução preferida, a frequência nominal e o clock arredondado ao kHz antes de medir os VBlanks. Na versão anterior, a verificação falhou nos três modos de 1920×1080 da suíte padrão e passou em 854×480 a 60 Hz. Com a correção, os quatro modos e os dois adicionais de 165 e 240 Hz passaram em VMs com Linux 7.3.5 e 6.18.60. A correção preserva a UAPI.

#### Refresh fracionário

**Implementado na árvore local em 15/12/2026, UAPI v17.** O [hermes-kmsctl](../tools/hermes-kmsctl/hermes_kmsctl.c) aceita até três casas decimais ou uma razão de inteiros. Por exemplo, `hold 1920x1080@60000/1001` e `hold 1920x1080@59.940` pedem 59940 mHz. As razões são arredondadas ao milihertz mais próximo. A mesma regra cobre 24000/1001, 30000/1001, 120000/1001 e 144000/1001.

Na [UAPI](../include/uapi/drm/hermes_kms_drm.h), a capacidade `HERMES_KMS_CAP_REFRESH_MILLIHZ` permite usar a flag `HERMES_KMS_SET_OUTPUT_REFRESH_MILLIHZ` em `SET_OUTPUT`. Sem essa flag, o valor continua em Hz inteiros. O CVT recebe a taxa inteira mais próxima para definir os intervalos de sincronização. O driver ajusta a largura visível e calcula `clock_kHz = arredondar(htotal × vtotal × mHz / 1000000)`. O estado separa o pedido (`requested_refresh_millihz`) da taxa calculada pelo clock e pelos totais do CRTC (`active_refresh_millihz`). A taxa ativa vale zero antes do scanout.

**Resultados em VM com Linux 7.3.5, quatro vCPUs, 1920×1080 e 240 esperas por modo.** O [teste](../scripts/vm-pacing-test.sh) confere o modo preferido em cache após a troca na mesma sessão, o clock em kHz, os dois campos de estado e o período do DRM em nanossegundos. A última coluna mede a cadência pelo tempo transcorrido em `WAIT_VBLANK`.

| Pedido em Hz | Clock em kHz | Taxa do modo em Hz | Período em ns | VBlank medido em Hz |
|---:|---:|---:|---:|---:|
| 23,976 | 63182 | 23,976169 | 41708081 | 23,9762 |
| 29,970 | 79793 | 29,969967 | 33366736 | 29,9700 |
| 59,940 | 172934 | 59,939968 | 16683358 | 59,9394 |
| 60 | 173107 | 59,999931 | 16666685 | 60,0002 |
| 119,880 | 369345 | 119,879843 | 8341685 | 119,8800 |
| 120 | 369715 | 119,999935 | 8333337 | 119,9990 |

Em 854×480, o pedido de 59941 mHz resultou em 59942 mHz ativos após o arredondamento do clock. O teste confirma que o estado distingue os dois valores. Não houve VBlanks perdidos nem overruns nas séries com Linux 7.3.5 e 6.18.60, inclusive com o temporizador alternativo do Hermes no 6.18.60. A série adicional do 6.18.60 também cobriu 143,856 Hz.

O cliente v7 continuou funcionando com o driver novo. Com o driver v16, a ferramenta nova aceitou 60 Hz e recusou o pedido fracionário antes de conectar a saída. Os parâmetros do módulo e do configfs permanecem em Hz inteiros. Falta validar a seleção do modo pelo KWin na AMD e medir a cadência da captura e do encoder em uma sessão real.

#### VRR virtual

O [Vibeshine](https://github.com/Nonary/libvirtualdisplay/blob/77d461d2fc842e62b294c29e5cbf22d755ddbd62/linux/vibeshine-drm/vkms_crtc.c#L421-L476) suspende o timer periódico em VRR e agenda cada apresentação respeitando o período mínimo do modo. Testei a [função de cálculo do prazo](https://github.com/Nonary/libvirtualdisplay/blob/77d461d2fc842e62b294c29e5cbf22d755ddbd62/linux/vibeshine-drm/vibeshine_drm_vrr.h) em userspace com 100 mil instantes e cinco casos de borda, incluindo a primeira apresentação e overflow.

A 60 Hz, se o último VBlank ocorreu em 0 ms, um flip que chega em 5 ms precisa aguardar até 16,67 ms. Em um cenário separado, um flip que chega em 21 ms pode ser atendido em 21 ms, enquanto a próxima janela periódica seria em 33,33 ms. Esse cálculo indica uma oportunidade de reduzir espera. O teste só cobre o prazo matemático.

O Hermes agora oferece [VRR por CRTC](driver-design.md#variable-refresh-rate). O teste em VM verifica um evento por flip, timestamps monotônicos, esperas DRM sem novos frames, desligamento e retorno à frequência fixa. Em Linux 7.3.9, no modo de 60 Hz, os oito flips antecipados tiveram intervalo médio de 16,68 ms. Os oito enviados após uma espera de 22 a 25 ms tiveram média de 23,89 ms. A publicação para captura em `atomic_flush` antecedeu o evento em 16,64 ms e 0,006 ms em média, respectivamente. Essa diferença mede o tempo entre dois pontos do driver e não inclui renderização, codificação ou rede.

### 4.7. Damage tracking avançado

Na release, o driver exporta um retângulo agregado; sequências perdidas exigem considerar o frame inteiro modificado. É seguro, mas pode ser ineficiente em desktops com alterações pequenas e distantes.

**Implementado na branch de desenvolvimento** — O [`GET_DAMAGE`](damage.md) devolve até 16 retângulos entre dois frames separados por até 16 sequências. No benchmark em VM, um consumidor que lê um a cada quatro frames enquanto uma linha é digitada em um terminal processa 22,5% dos pixels, em vez de 100%.

| Modelo | Característica |
|---|---|
| Retângulo agregado | Inclui regiões intermediárias não alteradas |
| Damage por regiões | Preserva regiões individuais |

A investigação cobriu múltiplos retângulos, histórico limitado por sequência, acumulação para consumidores atrasados, limites fixos e fallback full-frame quando não houver informação confiável. Jogos fullscreen provavelmente se beneficiam menos que desktops remotos.

### 4.8. Buffer cache e reutilização de descritores

Na branch de desenvolvimento, o cache de exportação conserva os DMA-BUFs dos oito objetos mais recentes por saída e fluxo. No teste com dois buffers alocados pelo driver a 1080p60 em VM, a mediana de `ACQUIRE_FRAME` caiu de 18,7 para 9,6 µs após a mudança (`d92d633`). O consumidor pode [reutilizar a importação](buffer-lifetime.md), mas ainda recebe descritores a cada aquisição. A sequência abaixo propõe enviar o descritor apenas na primeira vez que o buffer aparece.

```text
FRAME 1 → Buffer A + DMA-BUF + fence
FRAME 2 → Buffer B + DMA-BUF + fence
FRAME 3 → Buffer C + DMA-BUF + fence
FRAME 4 → Buffer A + nova fence
FRAME 5 → Buffer B + nova fence
```

Possíveis ganhos: menos criação/fechamento de descritores, importações redundantes, syscalls, alocações e overhead de encoder. A chave do cache deve considerar identidade, geração, sessão, permissões, revogação e lifetime; não confiar somente no framebuffer ID.

## 5. Gerenciamento completo de monitores

O monitor virtual deve ser tratado como um recurso independente do streaming.

### 5.1. Políticas de ciclo de vida

| Política | Comportamento | Exemplo |
|---|---|---|
| Persistent Display | Continua existindo após a aplicação encerrar; restaurável após reboot por userspace | Monitor secundário diário |
| Ephemeral Display | Removido quando proprietário encerra sessão ou perde o descritor de controle | Game streaming temporário |
| Managed Display | Serviço controla permissões, reconexão, recuperação e consumidores | Cloud gaming / VDI |

O driver já possui elementos para essas políticas, principalmente configfs e propriedade vinculada ao descritor. Unificar sob interface consistente sem quebrar API existente.

### 5.2. Identidade persistente

Cada monitor deve possuir identidade lógica independente de `/dev/dri/cardN`, `/dev/dri/renderDN`, ordem de inicialização, PID, sessão de streaming e índice de alocação temporário.

Proposta: UUID lógico + identidade EDID persistente + associação dinâmica ao card atual. Isso permite que compositores reconheçam o monitor recriado e preservem escala, posição e preferências quando suportado.

### 5.3. Perfis de monitor

Formalizar perfis configuráveis em userspace. Exemplos ilustrativos (não representam capacidades já verificadas de GPU/encoder):

| Perfil | Resolução | Refresh | HDR | Largura × altura física (mm) |
|---|---|---:|---|---|
| Gaming | 2560 × 1440 | 144 Hz | Sim | 597 × 336 |
| 4K HDR | 3840 × 2160 | 120 Hz | Sim | 708 × 398 |
| Desktop | 1920 × 1080 | 60 Hz | Não | 531 × 299 |
| Ultrawide | 3440 × 1440 | 165 Hz | Sim | 797 × 334 |
| Mobile | 2772 × 1280 | 120 Hz | Não | 153 × 71 |
| Headless | 1280 × 720 | 60 Hz | Não | Não definido |

Na branch de desenvolvimento, o [`hermes-kms-display`](display-profiles.md) cria, salva e restaura monitores do configfs, e um serviço systemd restaura os salvos na inicialização. O arquivo salvo usa `atributo=valor`.

Exemplo de formato JSON proposto; não é uma configuração atualmente aceita pelo driver nem pela ferramenta:

```json
{
  "name": "Gaming",
  "width": 2560,
  "height": 1440,
  "refresh_millihz": 144000,
  "hdr": true,
  "physical_width_mm": 597,
  "physical_height_mm": 336,
  "lifetime": "persistent"
}
```

Perfis futuros também podem incluir modos alternativos, limites de refresh, luminância HDR, identidade EDID, GPU preferida e política de persistência.

### 5.4. EDID personalizado e DisplayID

O Hermes-KMS já possui EDID sintético e testes com edid-decode. Expandir para:

- Importação de EDID binário validado e exportação do gerado.
- Perfis CTA-861 e DisplayID quando necessário.
- Identidade de fabricante, produto e serial.
- Resoluções e refresh fracionário personalizados.
- Dimensões físicas.
- Limites de luminância HDR e primárias configuráveis.
- Modos relevantes de orientação e aspect ratio.

Não anunciar capacidades que o driver não consegue representar corretamente. Validar tamanho, checksums, extensões, modos e coerência com formatos e propriedades DRM; EDID anunciado não comprova capacidade de toda a cadeia de captura.

### 5.5. Gerenciamento dinâmico de conectores

| Estratégia | Uso |
|---|---|
| Card persistente com conectores inativos | Desktop tradicional |
| Card dinâmico dedicado | Sessões isoladas |
| Pool de cards | Servidores multiusuário |
| Saídas ativadas sob demanda | Streaming |
| Configuração granular de topologia | Testes e usos avançados |

A criação de um card DRM novo durante uma sessão pode não ser tratada adequadamente por todos os compositores. Manter conectores dormentes dentro de um card já conhecido continua sendo uma estratégia válida.

## 6. HDR e gerenciamento de cores

O Hermes-KMS avançou com ACQUIRE_FRAME2, associando atomicamente metadados de cor ao framebuffer. A prioridade agora é correção de ponta a ponta.

```mermaid
flowchart TD
    A[Aplicação: conteúdo SDR ou HDR] --> B[Compositor: composição e gerenciamento de cor]
    B --> C[Hermes-KMS: framebuffer + metadata + fence]
    C --> D[Consumidor: conversão RGB para P010 ou NV12]
    D --> E[Encoder: bitstream e sinalização de cor]
    E --> F[Cliente: decodificação e apresentação]
```

Uma falha em qualquer etapa pode produzir imagem lavada, escura, saturada ou níveis de preto incorretos.

| Recurso | Prioridade |
|---|---|
| RGB de 8 e 10 bits | Essencial |
| HDR10 / PQ | Essencial |
| BT.2020 | Essencial |
| Full e limited range | Essencial |
| SDR-only por saída | Já introduzido na UAPI v15 |
| Transição SDR/HDR | Essencial |
| Cursor sobre HDR | Alta |
| Luminância configurável | Alta |
| HLG | Média |
| HDR10+ | Baixa |
| Dolby Vision | Fora do escopo inicial |

Full/limited range, conversão e outras características devem ser distinguidas entre o framebuffer DRM e a saída do encoder; não anunciar suporte no kernel quando é responsabilidade do consumidor.

Criar testes com padrões de cor conhecidos, medir digitalmente pixels antes e depois de captura e encoding, verificar sinalização do bitstream e transições. Isso permite detectar regressões sem inspeção visual em monitor HDR, especialmente enquanto o mantenedor não dispõe de um dispositivo HDR, embora a validação final de apresentação ainda exija hardware apropriado.

Fontes: [HDR capture contract](https://github.com/Open-Pantheon/Hermes-KMS/blob/main/docs/hdr-capture.md), [Hermes HDR integration](https://github.com/Open-Pantheon/Hermes/blob/main/docs/hermes_kms_hdr.md).

## 7. Segurança e isolamento

O driver já oferece tokens por sessão, revogação, ACLs, render nodes somente leitura e dispositivos independentes. Uma limitação importante está documentada no código: `hermes_kms_buffer_shared_with_other_session()` identifica um framebuffer compartilhado entre saídas de sessões diferentes, mas registra o evento em vez de necessariamente recusar exportação, para permitir espelhamento legítimo.

Fonte: [hermes_kms.c, função de detecção de compartilhamento](https://github.com/Open-Pantheon/Hermes-KMS/blob/main/kernel/hermes-kms/hermes_kms.c#L3009-L3055). As linhas podem mudar com novos commits.

Um DMA-BUF já entregue não pode simplesmente ser revogado pelo driver. A revogação do token impede novas aquisições autorizadas, mas não recolhe os descritores já exportados.

### 7.1. Modelos de segurança

```mermaid
flowchart TD
    subgraph Shared desktop
        C[Compositor compartilhado] --> A[Display A]
        C --> B[Display B]
    end
    subgraph Isolated sessions
        C1[Compositor A] --> D1[Card A]
        C2[Compositor B] --> D2[Card B]
    end
```

- **Shared desktop:** compartilhamento e espelhamento permitidos; não é uma fronteira forte entre usuários mutuamente desconfiados.
- **Isolated sessions:** cards e compositores separados; exige também políticas de isolamento de processos, buffers e dispositivos, inclusive a GPU real compartilhada.

O segundo modelo deve ser preferido para ambientes multiusuário com fronteiras de confiança distintas. Cards separados, sozinhos, não garantem isolamento completo.

### 7.2. Melhorias

- Limites de dispositivos por usuário.
- Limites de resolução e consumo de memória.
- Limites de aquisições pendentes e proteção contra exaustão de descritores.
- **Implementado** — Separação das permissões de controle e captura por meio de `hermes_kms_control_uid` e tokens de sessão.
- **Implementado** — Revogação de consumidores individuais, com um token por consumidor (UAPI v16, na branch de desenvolvimento).
- Auditoria de alterações administrativas, sem registrar tokens.
- **Testado** — Validação de campos reservados da UAPI no [teste de isolamento](../tests/session-isolation.c).
- **Testado** — Remoção de uma placa via configfs durante aquisições e esperas concorrentes.
- Fuzzing de ioctls e configfs.
- Revisão das operações de gerenciamento via render node e de todos os caminhos de autorização.

A interface atual não deve ser removida abruptamente; suas fronteiras devem ser formalizadas antes de estabilizar a UAPI. O driver não deve confiar em nome de executável ou PID como mecanismo primário de autorização.

Fonte: [DRM UAPI e render nodes](https://docs.kernel.org/gpu/drm-uapi.html).

## 8. DRM Writeback

A branch de desenvolvimento implementa um [conector de writeback opcional](writeback.md), desativado por padrão. A CPU compõe o plano primário e o cursor no framebuffer de destino. Em VM a 4K, a cópia levou 4,6 ms sem conversão de formato e 15,3 ms com conversão. DRM Writeback permite escrever o resultado do pipeline de display em um framebuffer de destino fornecido por userspace, com atomic commit, formatos anunciados e fences de conclusão.

| Captura Hermes-KMS | DRM Writeback |
|---|---|
| Exporta framebuffer existente | Escreve em framebuffer de destino |
| Interface privada | Interface DRM padronizada |
| Captura sem DRM master | Normalmente coordenado pelo proprietário KMS |
| Zero-copy possível | Pode exigir composição ou cópia |
| Cursor separado | Pode fornecer composição final, conforme implementação |
| Otimizado para consumidores independentes | Integrado ao pipeline KMS |

Manter como caminho opcional de interoperabilidade, nunca como substituto obrigatório da captura atual. Respeitar cursor, planes, gerenciamento de cores e sinalização de conclusão. Não anunciar propriedades sem implementar sua semântica. Avaliar ferramentas consumidoras reais antes de ampliar o recurso.

Fontes: [DRM/KMS](https://docs.kernel.org/gpu/drm-kms.html), [VKMS](https://github.com/torvalds/linux/tree/master/drivers/gpu/drm/vkms), [DRM Writeback core](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/drm_writeback.c).

## 9. Biblioteca e daemon

A branch de desenvolvimento inclui a [`libhermeskms`](libhermeskms.md), com sessão, aquisição, liberação, eventos e regiões alteradas. O daemon e os bindings para outras linguagens continuam como propostas.

```mermaid
flowchart TD
    A[Hermes / Sunshine / OBS / VDI / Python / outros apps] --> L[libhermeskms: descoberta, captura, eventos]
    L --> D[hermes-kmsd: gerenciamento opcional]
    L --> U[Direct UAPI: captura de baixa latência]
    D --> K[hermes_kms.ko]
    U --> K
```

O daemon não fica entre compositor e encoder no caminho de frames. Responsabilidades:

- Criação e remoção de monitores.
- Persistência de configurações e perfis.
- Políticas de acesso e quotas.
- Reconexão e recuperação de sessões.
- API Unix socket ou D-Bus.
- Integração com logind, systemd e polkit.

Captura continua direta entre aplicação e kernel. O SDK deve fornecer API C como base, com bindings opcionais Rust, Python e C++.

### 9.1. CLI proposta

Os comandos abaixo são exemplos de uma futura interface, não funcionalidades já implementadas.

```bash
hermes-kmsctl display create \
    --name "Gaming Monitor" \
    --resolution 2560x1440 \
    --refresh 144 \
    --hdr \
    --persistent

hermes-kmsctl display list
hermes-kmsctl display info gaming-monitor
hermes-kmsctl display disable gaming-monitor
hermes-kmsctl display remove gaming-monitor

hermes-kmsctl doctor
hermes-kmsctl benchmark
hermes-kmsctl capabilities --json
```

## 10. Desempenho e benchmarks

O README registra uma medição histórica em KWin/720p de aproximadamente 8 µs para ACQUIRE_FRAME e 180 µs para o caminho de cópia EVDI. A relação é 22,5× no overhead medido, não na latência total do streaming. Trata-se de uma medição do próprio projeto, não de um novo benchmark independente.

| Caminho | Overhead documentado |
|---|---:|
| Hermes-KMS | ~8 µs |
| EVDI | ~180 µs |

Fonte: [README Hermes-KMS](https://github.com/Open-Pantheon/Hermes-KMS/blob/main/README.md).

O [benchmark de captura](../tests/capture-bench.c) já mede o custo do driver sem GPU. O [script de VM](../scripts/vm-capture-bench.sh) padroniza as configurações e exporta resultados em JSON. A comparação entre Hermes-KMS, EVDI, VKMS e captura nativa do compositor ainda exige cargas equivalentes. Registrar GPU, driver, kernel, compositor, formato, modifier, resolução, refresh, método de medição, carga e número de consumidores.

### 10.1. Custo potencial de cópias

Para framebuffer RGB de 32 bits por pixel, sem compressão, padding ou outros overheads:

```text
bytes_por_frame = largura * altura * 4
volume_copiado_bytes_s = bytes_por_frame * fps * cópias * monitores
tráfego_estimado_leitura_escrita = 2 * volume_copiado_bytes_s
triple_buffering_por_monitor = 3 * bytes_por_frame
```

Exemplos para 120 FPS, uma cópia integral e um monitor, em unidades decimais:

| Resolução | Frame (MB) | Volume copiado (GB/s) | Leituras + escritas (GB/s) | Triple buffering (MB) |
|---|---:|---:|---:|---:|
| 1920 × 1080 | 8,29 | 1,00 | 1,99 | 24,88 |
| 2560 × 1440 | 14,75 | 1,77 | 3,54 | 44,24 |
| 3840 × 2160 | 33,18 | 3,98 | 7,96 | 99,53 |
| 7680 × 4320 | 132,71 | 15,93 | 31,85 | 398,13 |

Para outros FPS, números de cópias e monitores, aplicar as fórmulas. Zero cópias não significa zero tráfego de memória. Os valores não são resultados medidos nem representam necessariamente tráfego PCIe.

### 10.2. Métricas

| Categoria | Métrica |
|---|---|
| Latência | Commit → frame disponível |
| Latência | Frame disponível → acquire |
| Latência | Espera da producer fence |
| Latência | Importação GPU |
| Latência | Commit → encoding |
| Frame pacing | P50, P95, P99 de jitter |
| CPU | Tempo de CPU por frame |
| GPU | Tempo de conversão e utilização |
| Memória | RAM, VRAM, DMA-BUFs ativos |
| Estabilidade | Frames perdidos, ESTALE e retries |
| Escalabilidade | Sessões simultâneas |
| Energia | Consumo ativo e ocioso |
| Recuperação | Tempo de reconexão após falha |

O objetivo é consistência sob carga, não apenas FPS médio. Separar overhead de aquisição, espera de fence, conversão e encoding; não comparar uma operação de metadata com uma cópia completa como se fossem a mesma carga de trabalho.

## 11. Infraestrutura de testes

O repositório já possui testes UAPI, EDID, HDR, importação, sessões, multi-device, VBlank e stress de exportação. Expandir em quatro níveis:

| Nível | Frequência | Cobertura |
|---|---|---|
| 1 — Build e unitários | A cada PR | ABI, EDID, validação de parâmetros, KUnit, headers e análise estática |
| 2 — VMs | CI automatizado | IGT, atomic commits, hotplug, criação/destruição, concorrência, falhas de alocação e fuzzing |
| 3 — Hardware real | Execuções dedicadas | AMD, Intel, NVIDIA, ARM, compositores, HDR, cursor, modifiers, conteúdo integral, encoding |
| 4 — Stress | Antes de releases | Sessões longas, multi-monitor, suspend/resume, crashes, recuperação e atualização de drivers |

### 11.1. Ferramentas

| Ferramenta | Finalidade |
|---|---|
| IGT GPU Tools | Conformidade DRM/KMS |
| KUnit | Testes internos do kernel |
| KASAN | Erros de acesso à memória |
| KCSAN | Data races |
| UBSAN | Comportamento indefinido |
| Lockdep | Deadlocks e ordem de locks |
| Syzkaller | Fuzzing da interface do kernel |
| kmemleak | Vazamentos de memória |
| Sparse | Análise estática |
| Smatch | Defeitos em C |
| edid-decode | Conformidade EDID |
| modetest | Operações KMS |
| perf / ftrace | Profiling |
| Fault injection | Caminhos de erro |

### 11.2. Tracepoints

A branch de desenvolvimento tem tracepoints próprios para correlacionar DRM, GPU e encoder na mesma timeline, evitando depender apenas de logs e contadores debugfs.

```text
hermes_kms:frame_commit
hermes_kms:frame_acquire
hermes_kms:buffer_export
hermes_kms:buffer_release
hermes_kms:session_create
hermes_kms:session_revoke
hermes_kms:vblank_overrun
hermes_kms:output_hotplug
hermes_kms:writeback
```

Não expor tokens, conteúdo de frames ou outros dados sensíveis nos tracepoints.

## 12. Organização interna

Na release, o arquivo `hermes_kms.c` possui aproximadamente 6.141 linhas. A branch de desenvolvimento já o separou por subsistema, conforme a [organização do código](driver-design.md#source-layout). A estrutura abaixo é a proposta original e difere em alguns nomes; as pastas de userspace e testes não foram reorganizadas.

```text
kernel/hermes-kms/
├── Makefile
├── hermes_kms_drv.c
├── hermes_kms_drv.h
├── hermes_kms_device.c
├── hermes_kms_output.c
├── hermes_kms_crtc.c
├── hermes_kms_plane.c
├── hermes_kms_connector.c
├── hermes_kms_edid.c
├── hermes_kms_edid.h
├── hermes_kms_vblank.c
├── hermes_kms_frame.c
├── hermes_kms_cursor.c
├── hermes_kms_buffer.c
├── hermes_kms_fence.c
├── hermes_kms_session.c
├── hermes_kms_security.c
├── hermes_kms_configfs.c
├── hermes_kms_ioctl.c
├── hermes_kms_metrics.c
├── hermes_kms_trace.h
├── hermes_kms_compat.h
└── hermes_kms_writeback.c

include/uapi/drm/
└── hermes_kms_drm.h

userspace/
├── libhermeskms/
├── daemon/
├── cli/
└── bindings/

tests/
├── unit/
├── integration/
├── igt/
├── fuzz/
├── benchmarks/
└── hardware/
```

Continuar produzindo um único módulo `hermes_kms.ko`. Refatorar em PRs mecânicos separados de mudanças funcionais, mantendo UAPI, licenças e cobertura de testes. A granularidade final pode ser ajustada para evitar fragmentação excessiva e acoplamento circular.

## 13. Estabilização e upstream

A [estratégia de upstream](upstreaming.md) define a ordem das contribuições, os pré-requisitos e os critérios de parada.

Objetivo de longo prazo: levar pelo menos o núcleo genérico ao Linux upstream ou colaborar com VKMS e DRM para introduzir abstrações genéricas necessárias.

A adoção upstream poderia reduzir problemas de DKMS, mudanças internas do kernel, assinatura de módulos externos, Secure Boot, SteamOS, Bazzite e outras distribuições imutáveis — desde que essas distribuições incluam e habilitem a implementação.

Não submeter o driver inteiro imediatamente. VKMS já existe e é necessário justificar outra implementação virtual ou contribuir com recursos genéricos reaproveitáveis. Concentrar discussão em exportação eficiente de scanout, ausência de composição obrigatória por software, sessões de captura autorizadas e uso em cargas reais de produção. Estabilizar e documentar contratos UAPI, justificando extensões privadas.

Mesmo sem aceitação integral do Hermes-KMS no kernel, contribuições a DRM, VKMS, Mesa e compositores beneficiam diretamente o projeto.

## 14. Roadmap e backlog

As versões abaixo são sugestões de planejamento, não compromissos de release. Prioridade de correções críticas prevalece sobre a sequência de versões.

### v0.5 — Foundation

**Confiabilidade e correção**

- Auditoria de lifetime de buffers e fences.
- Segurança e concorrência.
- IGT, KUnit e sanitizers.
- Benchmarks reproduzíveis.
- Modularização interna.

### v0.6 — Interop

**Compatibilidade gráfica**

- GPU pairing nativo.
- NVIDIA zero-copy.
- Negociação de formatos.
- Validação AMD, Intel e ARM.
- HDR de ponta a ponta.

### v0.7 — Management

**Gerenciamento de monitores**

- libhermeskms.
- Daemon opcional.
- Identidade persistente.
- Perfis de monitor.
- API de eventos.
- EDID personalizado.

### v0.8 — Performance

**Otimizações avançadas**

- Refresh fracionário implementado na [UAPI v17 local](#refresh-fracionário). Falta validar a cadeia de captura e encoding.
- Pesquisa de VRR virtual.
- Damage tracking por regiões.
- Cache de buffers e imports.
- Captura assíncrona.
- Escalabilidade multiusuário.

### v0.9 — Standards

**Padronização e distribuição**

- DRM Writeback.
- Integrações externas.
- Distribuições imutáveis.
- Documentação completa da UAPI.
- Candidatos a contribuições upstream.

### v1.0 — Stable

**Infraestrutura de produção**

- UAPI estável.
- SDK estável.
- Matriz pública de compatibilidade.
- Benchmarks públicos.
- Isolamento documentado.
- Política de manutenção e regressões.

### 14.1. Backlog inicial de implementação

**Revisão de 21/12/2026 — 17 de 18 itens concluídos.** A revisão considera a branch local `test/vm-sanitizer-ci` em `4bc03c6` com as alterações locais ainda sem commit. A UAPI permanece na v19, e os recursos novos são anunciados por bits de capacidade. As marcações indicam a conclusão da tarefa descrita, independentemente de publicação em release. Itens parciais continuam abertos.

P0 indica prioridade crítica, P1 alta, P2 média e P3 de longo prazo.

- [x] **P0** — Auditar reutilização de buffers e release fences. A [auditoria](buffer-lifetime.md) mediu a janela de sobrescrita. O [protótipo de liberação limitada](#protótipo-de-liberação-limitada) foi testado em VM. Falta a liberação assíncrona por fence de GPU.
- [x] **P0** — Testar isolamento e revogação de sessões. O [teste de isolamento](../tests/session-isolation.c) cobre saídas, placas, substituição de sessões, descritores revogados e concorrência com oito threads.
- [x] **P0** — Integrar IGT e sanitizers ao CI. O [job de VMs](../.github/workflows/ci.yml) integra IGT 2.6, KASAN, UBSAN, lockdep e kmemleak. A [referência do IGT](../tests/igt-expected.txt) registra uma falha conhecida em `kms_addfb_basic size-max`. O [teste de KUnit](../scripts/vm-kunit-test.sh) executa 12 casos em um kernel com `CONFIG_KUNIT`.
- [x] **P0** — Criar benchmark padronizado de captura. O [benchmark em VM](../scripts/vm-capture-bench.sh) mede o caminho do driver com buffers próprios e importados, sem exigir GPU.
- [x] **P1** — Modularizar o código do kernel. O módulo foi [separado por subsistema](driver-design.md#source-layout) (`5bcdbc8`, `e4a6969`).
- [x] **P0** — Investigar GPU pairing upstream no KWin. O [relatório](kwin-gpu-pairing.md) documenta o diagnóstico, os testes AMD e a proposta para o backend DRM.
- [ ] **P0** — Validar GPU-origin allocation na NVIDIA. **Parcial.** O [experimento com a RTX 5060 Ti][nvidia-probe] confirmou alocação, importação PRIME e pixels via EGL/GL/CUDA sem KWin. Na sessão com KWin 6.8.2, o compositor ainda entregou um buffer em memória do sistema.
- [x] **P1** — Expandir validação de HDR e cores. O [teste de cores](../scripts/vm-color-pipeline-test.sh) compara os pixels capturados, confere a sinalização do bitstream HEVC e as cores decodificadas. Usa encoder por software. Conversores e encoders de GPU ficam em aberto.
- [x] **P1** — Criar libhermeskms. A [biblioteca](libhermeskms.md) cobre aquisição, liberação, eventos e compatibilidade com drivers anteriores.
- [x] **P1** — Implementar identidade e perfis persistentes. O [`hermes-kms-display`](display-profiles.md) salva os monitores do configfs e os restaura com o mesmo EDID após reiniciar.
- [x] **P1** — Adicionar notificações assíncronas. Os [eventos por saída](events.md) chegam pelo `epoll` (`afc15b9`, `4bc03c6`).
- [x] **P1** — Implementar [refresh fracionário](#refresh-fracionário). A UAPI v17, o driver e o CLI aceitam milihertz. A precisão e a compatibilidade foram verificadas em VM.
- [x] **P2** — Expandir damage tracking. O [`GET_DAMAGE`](damage.md) devolve até 16 regiões e cobre frames perdidos.
- [x] **P2** — Investigar cache de aquisições. O [cache de exportação](#48-buffer-cache-e-reutilização-de-descritores) foi ampliado e medido. Evitar o reenvio de descritores permanece uma proposta.
- [x] **P2** — Implementar DRM Writeback opcional. O [conector](writeback.md) passa nos seis testes `kms_writeback` do IGT.
- [x] **P2** — Investigar VRR virtual. A [análise do agendamento](#vrr-virtual) cobre o algoritmo e os critérios de teste. A implementação passou nos testes em VM. A validação no compositor continua em aberto.
- [x] **P2** — Criar integração genérica com OBS e outros hosts. A [fonte para OBS](obs.md) foi testada em VM com a libobs e renderização por software. O documento também descreve os passos para outros hosts. Falta testar em uma sessão desktop com GPU real.
- [x] **P3** — Preparar estratégia de upstream. O [documento](upstreaming.md) define a ordem, os pré-requisitos e os critérios de parada. Nenhum patch foi enviado.

### 14.2. Próximo item recomendado

**Validar em hardware real.** O único item aberto do backlog é o caminho NVIDIA, descrito em [validação externa](#validação-externa-pendente). Na AMD, vale aproveitar a mesma preparação para testar a fonte do OBS em uma sessão desktop, comparando cores SDR e HDR com o monitor virtual, e para medir a cadência fracionária até o encoder.

#### Outras melhorias que podem ser testadas localmente

Todos os itens desta tabela foram implementados, medidos ou testados localmente.

| Referência | O que aproveitar no Hermes | Como validar |
|---|---|---|
| [Vibeshine, seleção de GPU](https://github.com/Nonary/libvirtualdisplay/blob/77d461d2fc842e62b294c29e5cbf22d755ddbd62/linux/kwin_gpu_interposer.cpp#L176-L215) | **Implementado.** O [preload do Hermes](../tools/hermes-kms-gpu-pair/hermes_kms_gpu_pair.c) guarda o endereço PCI anunciado ao compositor e confere o descritor depois de abri-lo. | Simular renumeração de `renderD*` entre enumeração e abertura. Verificar que a seleção explícita nunca usa outra GPU e que o caminho original continua disponível. |
| [Vibeshine, apresentação](https://github.com/Nonary/libvirtualdisplay/blob/77d461d2fc842e62b294c29e5cbf22d755ddbd62/linux/vibeshine-drm/vkms_drv.c#L877-L909) | **Medido.** O [benchmark de captura](../scripts/vm-capture-bench.sh) já separa os dois instantes. A 1080p60 em VM, a publicação ocorre 32 µs (p50) e 46 µs (p99) após o envio do flip. O evento de conclusão chega em 16,66 ms (p50) e 16,71 ms (p99). | Correlacionar sequência, horário de aquisição e evento de flip no benchmark em VM. Comparar p50 e p99. |
| [Vibeshine, proteção de leitura](https://github.com/Nonary/libvirtualdisplay/blob/77d461d2fc842e62b294c29e5cbf22d755ddbd62/linux/vibeshine-drm/vkms_capture.c#L41-L69) | O caminho opcional espera a saída dos leitores. O Hermes implementou o [limite de um VBlank e a sinalização de expiração](buffer-lifetime.md). | Simular consumidor lento, encerramento e revogação durante a leitura. Conferir sobrescritas e progresso do compositor. |
| [EVDI, regiões alteradas](https://github.com/DisplayLink/evdi/blob/bd30781170116687cc6bc8615231dc8a9ab74205/module/evdi_painter.c#L142-L178) | **Implementado.** O [`GET_DAMAGE`](damage.md) devolve até 16 regiões. O EVDI combina duas quando o retângulo resultante custa no máximo a soma das áreas. | Medir pixels cobertos e custo de processamento em texto, rolagem e vídeo. Preservar o quadro completo após lacunas de sequência. |
| [EVDI, eventos DRM](https://github.com/DisplayLink/evdi/blob/bd30781170116687cc6bc8615231dc8a9ab74205/module/evdi_painter.c#L322-L377) | **Implementado.** Os [eventos por saída](events.md) consolidam atualizações do cursor e usam um descritor por saída. | Testar `epoll` com dois monitores, fila cheia e revogação. Garantir que desconexão e revogação permaneçam observáveis. |
| [VKMS, VBlank](https://github.com/torvalds/linux/blob/741be8d29b7ed4f9410ff8e70589e93b816f150a/drivers/gpu/drm/vkms/vkms_crtc.c#L167-L203) | **Testado.** O Hermes já segue o modelo de armar o evento para o próximo VBlank. O [teste de transições](../scripts/vm-flip-events-test.sh) envia flips antes de trocar a taxa ou a resolução e de desligar e religar a saída. Cada flip recebeu exatamente um evento. | Alternar 60/144 Hz, desligar e religar a saída com flips pendentes. Procurar eventos duplicados ou ausentes. |

#### Validação externa pendente

A [integração local da UAPI 20](nvidia.md) traz os testes da branch experimental, identificação do exportador PRIME por frame, negociação de layouts e ajustes no pareamento do KWin. A comparação inclui Vibeshine DRM, NVIDIA DRM, Sunshine e NvFBC. A validação com NVENC continua em aberto.

**P0 — NVIDIA com KWin e NVENC.** A validação exige uma máquina NVIDIA e pode seguir separadamente. O teste isolado já demonstrou que a GPU consegue produzir um buffer compatível. Falta verificar se o compositor entrega esse buffer ao Hermes-KMS durante o streaming.

1. Em uma máquina NVIDIA, comparar o KWin original com o pareamento ativado, mantendo o mesmo modo de vídeo e a mesma carga. Registrar versões, formato, modificador e origem do DMA-BUF.
2. Confirmar que o buffer veio de `nvidia_drm` e que o NVENC recebe o conteúdo sem cópia pela CPU. Verificar a imagem inteira em movimento, inclusive além dos primeiros 2 MiB, e a sincronização durante a reutilização dos buffers.
3. Repetir após troca de resolução e reconexão. Encerrar a sessão e verificar se a VRAM foi liberada. Manter o fallback por CPU até esses critérios passarem.

[nvidia-probe]: https://github.com/Open-Pantheon/Hermes-KMS/blob/ba43692a761ca8b0a68c1cce19709e502ef25982/docs/kwin-nvidia-prime-scanout.md#confirmed-behavior-on-rtx-5060-ti

## 15. Fora do escopo

| Funcionalidade | Motivo |
|---|---|
| Encoder dentro do kernel | Responsabilidade de userspace |
| Renderizador Vulkan próprio | Fora do escopo do driver |
| Protocolo de streaming | Responsabilidade do host |
| Compressão de vídeo no kernel | Complexidade e superfície de ataque |
| Gerenciamento de áudio | Subsistema independente |
| Injeção de input dentro do KMS | Outro componente |
| Regras específicas para Hermes | Prejudicam integrações externas |
| Emulação completa de GPU | Muda completamente o escopo |
| Reescrita imediata em Rust | Custo e risco de regressão |
| Suporte fictício a capacidades DRM | Pode quebrar compositores |
| Dependência obrigatória de daemon | Prejudica usos simples e especializados |

Manter kernel especializado e permitir que componentes em userspace ofereçam recursos adicionais.

## 16. Referências

### Projetos e drivers

| Referência | Área |
|---|---|
| [Hermes-KMS](https://github.com/Open-Pantheon/Hermes-KMS) | Código e documentação do projeto |
| [Linux VKMS](https://github.com/torvalds/linux/tree/master/drivers/gpu/drm/vkms) | Arquitetura DRM virtual |
| [VKMS documentation](https://docs.kernel.org/gpu/vkms.html) | Configfs e testes |
| [DisplayLink EVDI](https://github.com/DisplayLink/evdi) | API e gerenciamento |
| [Nonary libvirtualdisplay](https://github.com/Nonary/libvirtualdisplay) | Identidade, leases e gerenciamento |
| [Monitorize-VKMS](https://github.com/vinnavannewton/monitorize-vkms) | Monitores dinâmicos |
| [Microsoft IddCx](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/indirect-display-driver-model-overview) | Arquitetura de display indireto |
| [Virtual Display Driver](https://github.com/VirtualDrivers/Virtual-Display-Driver) | Funcionalidades |
| [Linux Virtual Display Driver](https://github.com/VirtualDrivers/Linux-Virtual-Display-Driver) | UX baseada em XRandR |
| [AMDGPU](https://github.com/torvalds/linux/tree/master/drivers/gpu/drm/amd/amdgpu) | Virtual display |
| [Intel i915](https://github.com/torvalds/linux/tree/master/drivers/gpu/drm/i915) / [Xe](https://github.com/torvalds/linux/tree/master/drivers/gpu/drm/xe) | Atomic commits, fences e memória |
| [NVIDIA Open GPU Kernel Modules](https://github.com/NVIDIA/open-gpu-kernel-modules) | DRM e interoperabilidade NVIDIA |
| [NVIDIA Nova](https://docs.kernel.org/gpu/nova/index.html) | Organização e segurança |
| [VirtIO GPU](https://github.com/torvalds/linux/tree/master/drivers/gpu/drm/virtio) | Recursos e múltiplos scanouts |
| [QXL](https://github.com/torvalds/linux/tree/master/drivers/gpu/drm/qxl) | Driver de display virtualizado |
| [GUD](https://github.com/torvalds/linux/tree/master/drivers/gpu/drm/gud) | Damage tracking |
| [VC4](https://github.com/torvalds/linux/tree/master/drivers/gpu/drm/vc4) / [V3D](https://github.com/torvalds/linux/tree/master/drivers/gpu/drm/v3d) | Display e render separados |
| [Rockchip DRM](https://github.com/torvalds/linux/tree/master/drivers/gpu/drm/rockchip) / [Panfrost](https://github.com/torvalds/linux/tree/master/drivers/gpu/drm/panfrost) | Display e GPU independentes |
| [MSM DRM](https://github.com/torvalds/linux/tree/master/drivers/gpu/drm/msm) | Pipeline e writeback |
| [Mesa](https://gitlab.freedesktop.org/mesa/mesa) | GPU pairing e GBM |
| [KWin](https://invent.kde.org/plasma/kwin) | Integração compositor |
| [Gamescope](https://github.com/ValveSoftware/gamescope) | Composição e frame pacing |

### Contratos, padrões e validação

| Referência | Área |
|---|---|
| [Linux DRM/KMS](https://docs.kernel.org/gpu/drm-kms.html) | Contratos DRM |
| [DRM userspace API](https://docs.kernel.org/gpu/drm-uapi.html) | UAPI, render nodes e hot-unplug |
| [Linux DMA-BUF](https://docs.kernel.org/driver-api/dma-buf.html) | Memória e sincronização |
| [DMA-BUF Exchange](https://docs.kernel.org/userspace-api/dma-buf-alloc-exchange.html) | Interoperabilidade |
| [PipeWire DMA-BUF](https://docs.pipewire.org/devel/page_dma_buf.html) | Acquire/release synchronization |
| [Wayland linux-drm-syncobj-v1](https://wayland.app/protocols/linux-drm-syncobj-v1) | Explicit synchronization |
| [Configfs](https://docs.kernel.org/filesystems/configfs.html) | Ciclo de vida de objetos |
| [IGT GPU Tools](https://gitlab.freedesktop.org/drm/igt-gpu-tools) | Conformidade |
| [KUnit](https://docs.kernel.org/dev-tools/kunit/index.html) | Testes unitários |
| [Syzkaller](https://github.com/google/syzkaller) | Fuzzing |
| [edid-decode](https://git.linuxtv.org/edid-decode.git/) | Conformidade EDID |

## 17. Conclusão e limitações

O Hermes-KMS tem potencial para se tornar um dos drivers de monitores virtuais mais completos do Linux. O objetivo não deve ser adicionar funcionalidades indiscriminadamente, mas entregar cinco propriedades:

1. **Universal:** diferentes GPUs, compositores e aplicações, sem hacks obrigatórios.
2. **Performático:** zero CPU readback, sincronização correta e baixa latência mensurável.
3. **Seguro:** isolamento de sessões, controle de acesso e gerenciamento confiável dos recursos.
4. **Conveniente:** criação, alteração, persistência e remoção de monitores através de API simples.
5. **Confiável:** testes abrangentes, UAPI estável e recuperação sem comprometer o desktop.

As taxas inteiras e fracionárias passaram nos testes de temporização em VM. O [próximo trabalho](#142-próximo-item-recomendado) é validar em hardware real. A validação NVIDIA e o suporte nativo no compositor continuam em aberto.

**Limitações da revisão** — Foram consultados o código, o histórico e os resultados do projeto. A seção 4.6 inclui medições locais em VM e um teste isolado do cálculo de VRR. A comparação dos drivers não inclui um benchmark entre eles nem a execução da suíte completa de CI. As versões e prioridades continuam sendo sugestões de planejamento.

**Visão final:** Hermes-KMS — A universal, high-performance virtual display infrastructure for Linux. Não apenas o driver de monitor virtual do Hermes, mas uma infraestrutura que outros projetos escolhem quando precisam de um monitor virtual.
