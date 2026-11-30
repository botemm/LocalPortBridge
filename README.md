# LocalPortBridge

LocalPortBridge — портативна Windows-програма, яка переадресовує конкретний `IP:порт` на інший `IP:порт` (TCP та UDP).

Вона особливо зручна разом із тунелями на кшталт ZeroTier, WireGuard або інших VPN. Якщо вдома чи на об'єкті є пристрій у локальній мережі, а цей ноутбук його бачить, програма може відкрити потрібний сервіс у тунель. Інший комп'ютер тоді підключається не напряму до локальної мережі, а до IP цього ноутбука в тунелі.

Так само можна запустити програму, яка створює повністю локальний сервер, і перенаправити її трафік у тунель для одного або кількох інших пристроїв.

[Завантажити останній реліз](https://github.com/botemm/LocalPortBridge/releases/latest)

![LocalPortBridge](docs/screenshot.png)

## Можливості

- Додавання, редагування, вимкнення та видалення правил; зміни застосовуються одразу.
- Поле адреси приймає повний URL (`rtsp://…`, `http://…`) або `IP:порт`.
- Список IPv4-адрес комп'ютера оновлюється сам, коли тунель підключається або відключається.
- Протокол правила: TCP + UDP (типово), лише TCP або лише UDP.
- Кілька UDP-клієнтів одночасно, кожен отримує свої відповіді.
- Якщо IP тунелю ще не з'явився або порт зайнятий, правило чекає і пробує ще раз.
- Стан правила, кількість з'єднань і обсяг трафіку.
- Український та англійський інтерфейс.
- Правила зберігаються у `rules.tsv` поруч із `LocalPortBridge.exe`.

## Приклад

```text
10.147.17.5:8551 -> 192.168.1.10:554     камера з локальної мережі в тунель
10.147.17.5:8088 -> 127.0.0.1:8080       локальний веб-сервер цього комп'ютера
```

## Збірка

Потрібна Visual Studio 2022 або 2026 з набором **Desktop development with C++** («Розробка класичних застосунків на C++»).

1. Відкрийте `LocalPortBridge.sln`.
2. Угорі виберіть `Release` і `x64` (або `Debug` для налагодження).
3. **Build → Build Solution** (`Ctrl+Shift+B`). WebView2 SDK Visual Studio сама завантажить із NuGet.

Готова програма: `bin\x64\Release\LocalPortBridge.exe` — один файл, його можна копіювати куди завгодно. У `Debug` поруч з'являється ще `WebView2Loader.dll`.

Якщо перша збірка скаржиться, що WebView2 SDK немає: правою кнопкою на рішенні → **Restore NuGet Packages**, і зберіть ще раз.

Тести — проєкт `bridge_tests` у тому ж рішенні (`bin\x64\Release\bridge_tests.exe`).

З консолі все те саме робить `.\build.ps1` (або `.\build.ps1 -Configuration Debug`): збирає і запускає тести.

## Реліз

GitHub Actions (`.github/workflows/build.yml`) збирає та тестує кожен push у `main`. Новий тег `v*` додатково публікує реліз з архівом `LocalPortBridge-win-x64.zip`. Тег можна створити двома способами:

- на сайті: **Releases → Draft a new release**, ввести тег, наприклад `v1.1.0`, вибрати гілку `main` і натиснути **Publish release** — за кілька хвилин до релізу додасться архів, а якщо опис залишити порожнім, то й список змін із `CHANGELOG.md`;
- з консолі: `git tag v1.1.0` і `git push origin v1.1.0`.

## Примітки

- Для інтерфейсу потрібен Microsoft Edge WebView2 Runtime (у Windows 11 він уже є).
- Windows Firewall може попросити дозвіл, коли програма відкриває порт.
- Переадресація працює, доки програма відкрита.
- Це user-mode port relay. Він не замінює VPN або роутер; ICMP/ping не переадресовується.
- Сервіс бачить підключення від імені цього комп'ютера, а не з IP клієнта.
- Протоколи, які відкривають додаткові порти (наприклад RTSP over UDP), потребують налаштування: у плеєрі увімкніть `RTSP over TCP`.
- Підтримується лише IPv4.

## Перехід з версії 1.0

Покладіть новий `LocalPortBridge.exe` у стару папку: `rules.tsv` прочитається. Приховані правила типу `ipshare` (NAT через PowerShell), яких не було в інтерфейсі, більше не підтримуються; їхня копія залишається в `rules.tsv.bak`. Якщо вони колись створювали NAT, перевірте `Get-NetNat` і видаліть записи `ShiRouter_*` командою `Remove-NetNat`.

## English

LocalPortBridge is a portable Windows TCP/UDP port forwarder with a WebView2 control panel.

It is handy with ZeroTier, WireGuard and other VPN links: if a laptop can reach a device on the local network, LocalPortBridge can expose that one service on the laptop's tunnel IP. It can also expose a server that only listens on `127.0.0.1`.

- Rules apply immediately and are stored in `rules.tsv` next to the executable.
- Paste a full URL or `IP:port`.
- TCP + UDP, TCP only or UDP only; several UDP clients at once.
- Rules wait and retry while a tunnel IP is missing or a port is busy.
- Ukrainian and English interface.
- Build: open `LocalPortBridge.sln` in Visual Studio 2022/2026 and build `Release|x64`, or run `.\build.ps1`. Push a `v*` tag to publish a release.
