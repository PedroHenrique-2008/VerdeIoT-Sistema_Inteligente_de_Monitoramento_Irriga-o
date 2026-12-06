# 🌱 VerdeIoT — Sistema Inteligente de Monitoramento e Irrigação

O **VerdeIoT** é um projeto de monitoramento ambiental e controle de irrigação baseado no **ESP32-C6**. Ele coleta informações de sensores, apresenta os dados em um painel web e permite controlar uma bomba de água manualmente ou por automação.

## 📸 Painel do projeto

![Painel web do VerdeIoT](assets/dashboard-verdeiot.jpg)

*Captura do painel web em execução.*

## ✨ Funcionalidades

- Monitoramento da umidade do solo e detecção de água/chuva.
- Leitura de temperatura e umidade relativa do ar com DHT22.
- Exibição dos valores analógicos (ADC) e digitais dos sensores.
- Aprendizado adaptativo das faixas dos sensores, com armazenamento na memória Preferences.
- Controle da bomba em modo manual ou automático.
- Proteções por tempo máximo de acionamento e intervalo entre ciclos automáticos.
- Painel web responsivo servido pelo próprio ESP32.
- Mapa com Leaflet/OpenStreetMap, localização aproximada por IP e informações meteorológicas via serviços externos.
- Ponto de acesso local para acessar o painel mesmo quando o roteador não está disponível.

## 🧰 Componentes utilizados

| Componente | Função |
|---|---|
| ESP32-C6 | Microcontrolador e servidor web |
| Sensor de umidade do solo (saídas AO/DO) | Mede a condição do solo |
| Sensor de chuva (saídas AO/DO) | Detecta água na superfície |
| DHT22 | Mede temperatura e umidade do ar |
| Módulo relé | Comanda a alimentação da bomba |
| Bomba DC 12 V | Realiza a irrigação |
| Fonte externa 12 V | Alimenta a bomba |

## 🔌 Pinagem definida no código

| Sinal | GPIO do ESP32-C6 |
|---|---:|
| Saída analógica do sensor de solo (AO) | GPIO 0 |
| Saída analógica do sensor de chuva (AO) | GPIO 1 |
| DHT22 (DATA) | GPIO 2 |
| Saída digital do sensor de solo (DO) | GPIO 3 |
| Saída digital do sensor de chuva (DO) | GPIO 4 |
| Entrada de controle do relé | GPIO 5 |

> **Atenção:** confira o pinout da sua placa ESP32-C6 antes de montar. Os GPIOs disponíveis podem variar conforme a placa. Verifique também se as saídas dos módulos são compatíveis com 3,3 V; não aplique 5 V diretamente a um GPIO do ESP32-C6.

## 🧩 Diagrama esquemático

O diagrama abaixo representa as ligações funcionais previstas no código. As linhas de alimentação da bomba são separadas das conexões de sinal do microcontrolador.

```mermaid
flowchart LR
    subgraph Sensores
      S[Sensor de solo<br/>AO e DO]
      R[Sensor de chuva<br/>AO e DO]
      D[DHT22<br/>DATA]
    end

    subgraph ESP[ESP32-C6]
      A0[GPIO 0 e GPIO 3]
      A1[GPIO 1 e GPIO 4]
      A2[GPIO 2]
      W[Wi-Fi + painel web<br/>API HTTP]
      G[GPIO 5]
    end

    S -->|AO / DO| A0
    R -->|AO / DO| A1
    D -->|DATA| A2
    A0 --> W
    A1 --> W
    A2 --> W
    W --> G
    G -->|IN1| M[Módulo relé]

    F[Fonte externa 12 V] -->|Alimentação| C[Contato COM do relé]
    C -->|Contato NO| P[Bomba DC 12 V]
    F -->|Negativo da fonte| P
```

### Resumo das ligações de potência

- A fonte externa de **12 V** alimenta a bomba através dos contatos do relé.
- O positivo da fonte vai ao **COM** do canal utilizado; o **NO** vai ao positivo da bomba.
- O negativo da bomba vai ao negativo da fonte.
- O ESP32 controla apenas a entrada **IN** do módulo relé. A bomba não deve ser alimentada pelo ESP32.
- Use módulo relé e fonte dimensionados para a corrente da bomba. Mantenha conexões protegidas contra água e peça ajuda a um adulto responsável na montagem elétrica.

> O diagrama é funcional, não representa o circuito interno dos módulos nem substitui a conferência dos terminais e das especificações dos componentes.

## 💻 Trecho do código

O programa utiliza `analogRead()` para obter as leituras analógicas e `digitalRead()` para consultar as saídas digitais dos módulos:

```cpp
void readAnalogSensors() {
  soilRaw = soilFilter.update(analogRead(PIN_SOIL));
  rainRaw = rainFilter.update(analogRead(PIN_RAIN));

  soilDigital = digitalRead(PIN_SOIL_DO);
  rainDigital = digitalRead(PIN_RAIN_DO);

  updateAdaptive();
}
```

As leituras passam por um filtro de média móvel. Em seguida, `updateAdaptive()` atualiza os limites observados e calcula percentuais relativos à faixa aprendida pelo sistema.

## ⚙️ Como funciona a irrigação

- **Manual:** o usuário aciona ou desliga a bomba pelo painel. O código limita o acionamento manual a 30 segundos.
- **Automático:** quando a leitura relativa do solo indica valor igual ou inferior a 30%, o sistema pode iniciar a irrigação. O ciclo termina ao atingir 55% ou após 20 segundos.
- Após um ciclo automático, há um intervalo de segurança de 120 segundos antes de outro ciclo.
- O modo inicial é manual, como medida de segurança.

**Observação:** os percentuais de solo e chuva são estimativas relativas às leituras ADC mínimas e máximas aprendidas; não são medições laboratoriais de umidade. A faixa precisa ser observada e validada nas condições reais de uso.

## 🌐 Acesso ao painel

O ESP32-C6 cria uma rede local de configuração:

- **Rede Wi-Fi:** `VerdeIoT-Config`
- **Endereço do painel:** `http://192.168.4.1`

Também pode conectar-se a um roteador Wi-Fi para permitir o acesso pela rede local. O painel e as leituras locais continuam disponíveis pelo ponto de acesso mesmo sem internet. Recursos externos, como mapa e previsão do tempo, dependem de conexão com a internet.

## 🚀 Instalação básica

1. Instale o suporte de placas ESP32 no Arduino IDE.
2. Instale a biblioteca **DHT sensor library** (Adafruit).
3. Abra o arquivo `trabalhor_escola.ino`.
4. Configure o nome e a senha do seu Wi-Fi no código, se desejar usar o roteador.
5. Confira a pinagem e as ligações antes de energizar o circuito.
6. Selecione a placa ESP32-C6 correspondente e a porta correta no Arduino IDE.
7. Envie o programa e acesse `http://192.168.4.1` conectado à rede `VerdeIoT-Config`.

## 📚 Bibliotecas e serviços

- **Arduino core para ESP32** — suporte ao microcontrolador.
- **DHT sensor library** — leitura do DHT22.
- **WebServer**, **WiFi** e **Preferences** — bibliotecas do ambiente ESP32 usadas pelo sketch.
- **Leaflet** e **OpenStreetMap** — mapa no painel.
- **IPWho.is** — estimativa de localização por IP.
- **Open-Meteo** — dados meteorológicos.

## 🔐 Segurança e publicação

Antes de enviar o projeto para um repositório público, substitua as credenciais pessoais de Wi-Fi no sketch e não publique senhas. Altere também a senha padrão do ponto de acesso. Mantenha a bomba desligada durante os primeiros testes de leitura e confirme a lógica do relé antes de conectar a alimentação de 12 V.

## 📄 Licença

Defina aqui a licença de distribuição do projeto, caso queira permitir que outras pessoas reutilizem ou modifiquem o código.
