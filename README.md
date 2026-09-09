# Router

Router - портативна Windows-програма для переадресації конкретного `IP:port` на інший локальний `IP:port`.

Вона особливо зручна разом із тунелями на кшталт ZeroTier, WireGuard або інших VPN. Наприклад, якщо вдома чи на об'єкті є пристрій у локальній мережі, а цей ноутбук його бачить, Router може "видати" потрібний сервіс у тунель. Інший комп'ютер тоді підключається не напряму до локальної мережі, а до IP цього ноутбука в тунелі.

Так само можна запустити програму, яка створює повністю локальний сервер, і через Router перенаправити її TCP/UDP-трафік у тунель для одного або кількох інших пристроїв.

[Завантажити архів релізу v1.0.0](https://github.com/botemm/LocalPortBridge/archive/refs/tags/v1.0.0.zip)

![Router interface](docs/screenshot.png)

## Можливості

- Додавання, редагування, вимкнення та видалення правил.
- Зміни застосовуються одразу, без перезапуску програми.
- Поле "Що розшарити" приймає повний URL або формат `IP:port`.
- Вибір локального IP, на якому буде доступний сервіс.
- Одне правило автоматично слухає TCP і UDP на вибраному порту.
- Правила зберігаються у `rules.tsv` поруч із `Router.exe`.
- В інтерфейсі є українська інструкція та перемикач на English.

## Приклад

```text
192.168.1.110:8551 -> 192.168.1.10:554
192.168.1.110:8088 -> 127.0.0.1:8080
```

Перший приклад може видати RTSP-камеру в тунель. Другий може видати локальний веб-сервер, який працює тільки на цьому комп'ютері.

## Збірка

```powershell
.\build.ps1
```

Готовий файл:

```text
build\Release\Router.exe
```

Згенерований Visual Studio проєкт:

```text
build\Router.slnx
```

## Примітки

- WebView2 UI використовує локальний control server на першому вільному порту, починаючи з `19188`.
- Windows Firewall може попросити дозвіл, коли програма відкриває публічний listen port.
- Це user-mode port relay. Він працює з TCP/UDP портами, але не замінює повноцінний VPN/router.
- ICMP/ping і протоколи без портів не входять у `IP:port` переадресацію.
- Для RTSP часто найнадійніше увімкнути `RTSP over TCP` у плеєрі.

## English

Router is a portable Windows IP:port forwarder with a WebView2 control panel.

It is especially useful with tunnels such as ZeroTier, WireGuard, or other VPN links. If a laptop can reach a local device at home or on site, Router can expose a selected service through the tunnel so another computer can access it via the laptop's tunnel IP.

You can also run an application that creates a local-only server and use Router to forward its TCP/UDP traffic into the tunnel for one or more other devices.

Features:

- Add, edit, disable, and delete forwarding rules.
- Changes apply immediately.
- The source field accepts a full URL or `IP:port`.
- Local IPv4 address dropdown for the listen side.
- One rule listens on both TCP and UDP on the selected port.
- Rules are stored in `rules.tsv` next to `Router.exe`.
- The UI includes Ukrainian instructions with an English toggle.
