# ESP32 Token Usage Monitor

Monitor experimental de utilização do ChatGPT em um ESP32-C3 SuperMini, com display OLED SSD1306 e interface web local.

> **Aviso:** o login e a consulta reutilizam endpoints internos não documentados do ChatGPT e um client ID encontrado em uma implementação de terceiros. Não são APIs públicas oficialmente suportadas pela OpenAI; podem parar de funcionar ou ter seu uso restringido. O projeto não é afiliado à OpenAI.

## Hardware

- ESP32-C3 SuperMini
- OLED SSD1306 I²C, 128×32, endereço `0x3C`

## Configuração

Crie `secrets.h` na pasta do sketch (ele é ignorado pelo Git):

```cpp
#pragma once
const char *WIFI_SSID = "SEU_WIFI";
const char *WIFI_PASSWORD = "SENHA_WIFI";
```

Instale as bibliotecas **Adafruit SSD1306** e **Adafruit GFX** pela Arduino IDE. `WebServer`, `Preferences`, Wi-Fi e mbedTLS são fornecidos pelo core Arduino para ESP32.

Selecione a placa ESP32-C3, compile e grave `token_usage.ino`. Quando o Wi-Fi conectar, o ESP32 chama `server.begin()` para a interface HTTP na porta **80**; abra `http://<IP-do-ESP32>/` em um dispositivo na mesma rede local. O IP atual aparece no Serial Monitor após a conexão e pode mudar após reconexões. Consulte `/api/status` para confirmar que a interface está respondendo.

O Serial Monitor usa **115200 baud** e mostra o status Wi-Fi, pedidos de reconexão do sketch, backoff, IP local e chamadas de início/pausa do servidor. O número de tentativa conta os pedidos feitos pelo firmware; o driver Wi-Fi ainda pode realizar atividade interna entre eles. O sketch não imprime SSID, senha ou tokens; porém, o core ESP32 pode imprimir informações da rede em **Core Debug Level: Verbose**, então use `None` ou `Error` ao compartilhar logs. No ESP32-C3 SuperMini com USB nativo, habilite **Tools → USB CDC On Boot → Enabled** na Arduino IDE e selecione a porta USB correta; sem CDC habilitado, `Serial` pode estar direcionado à UART em vez do USB conectado ao computador.

## Teste de recuperação do Wi-Fi

1. Desligue o ponto de acesso e reinicie o ESP32. O OLED mostra o estado, número da próxima tentativa e backoff; o firmware não bloqueia o `setup()` esperando o Wi-Fi.
2. Ligue o ponto de acesso. O firmware permite até 60 segundos para associação e obtenção de IP antes de reiniciar uma tentativa ainda pendente; falhas subsequentes usam backoff crescente, limitado a 30 segundos.
3. Quando o Serial Monitor informar o IP local, abra `http://<IP>/` e confirme que a interface e `/api/status` respondem. `WebServer::begin()` não retorna confirmação de `bind/listen`, então o teste HTTP é a confirmação operacional.
4. Desligue o ponto de acesso durante a operação. O OLED deve indicar a desconexão e o estado da tentativa. Ligue-o novamente e confirme no Serial o novo IP e a resposta da interface; o IP pode mudar.

A consulta de utilização depende do relógio UTC sincronizado por NTP. Se a hora ainda não estiver sincronizada, `/api/chatgpt/usage` responde `503` com estado de aguardo em vez de calcular um reset incorreto.

## Segurança e limitações

- Não encaminhe a porta 80 para a internet. O callback OAuth é transferido pela rede local em HTTP.
- Tokens OAuth são guardados na NVS; a NVS/flash não está criptografada por padrão. A proteção em repouso exige configurar criptografia de flash/NVS.
- O OAuth depende de um client ID e endpoints não oficiais. Uma rejeição do provedor deve ser tratada como limitação, sem contornos.
- `root_ca.h` contém autoridades certificadoras para validação TLS das chamadas externas. Uma rotação da cadeia pode exigir atualização dos certificados.
- Não versione `secrets.h`, tokens, URLs de callback ou credenciais.
