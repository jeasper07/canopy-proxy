# 🌿 Canopy Proxy

**An in-game toolkit for Growtopia.** Canopy Proxy sits between the game and
the Growtopia servers and adds tools you control from normal game windows:
a surgery bot, auto farm, vend finder, visual clothes and more.

[💬 Discord](https://discord.gg/pc5muVbG6c) · [⬇️ Download](../../releases/latest) · [📜 License](LICENSE)

> [!CAUTION]
> **For educational purposes only.** This project shows how a game client,
> its login traffic and a packet proxy work together. It is not meant to be
> used on live accounts, and the author takes no responsibility for how it is
> used.

> [!WARNING]
> **Use at your own risk.** Using a proxy or automation breaks the Growtopia
> Terms of Service. Accounts can be shadow-banned or banned. No proxy is
> "ban-proof" - this one included.

---

## ✨ Features

| | |
|---|---|
| 🩺 **Surgery bot** | Picks every tool by itself, following the Growtopia wiki rules |
| 🌾 **Auto farm** | Farm, plant, harvest and collect automatically |
| 🛒 **Vend tools** | Find vending machines in worlds you visited, buy fast |
| 🔎 **World scan** | Every block and floating item of the world, with search |
| 👕 **Visual clothes & names** | Wear anything, change your name and title - only you see it |
| ☢️ **Auto geiger** | Walks to the Geiger Counter crystal |
| 🪟 **In-game menu** | Everything runs from game windows - type `/proxy` |

---

## 🚀 Getting started

1. ⬇️ Download **`CanopyProxy.exe`** from the [Releases](../../releases/latest) page.
   It is a single file - nothing to install.
2. 🖱️ Double-click it and allow the administrator prompt.
3. 🎮 The proxy starts Growtopia by itself. Press **Play Online**.
4. ✅ When the window says `Connected to Growtopia`, the `/proxy` menu opens
   in the game. Type **`/proxy`** any time to open it again.

To stop the proxy, just close its window.

> [!NOTE]
> Settings, logs and the certificate are kept in **`C:\canopy-proxy`** -
> never next to the exe, so you can run it from the desktop. Delete that
> folder to reset the proxy.

---

## 🎮 Commands

### 🏠 Menu
| Command | What it does |
|---|---|
| `/proxy`, `/menu` | Main window |
| `/settings` | Every setting in one window |

### 🤖 Automation
| Command | What it does |
|---|---|
| `/surg`, `/as` | Surgery bot window / auto-surgery on-off |
| `/autofarm`, `/farm` | Auto Farm window / start-stop |
| `/autoplant [seed]`, `/autoharvest` | Plant & Harvest |
| `/autocollect`, `/ac` | Auto Collect |
| `/autoclear` | Break every block in the world |
| `/autogeiger` | Walk to the Geiger Counter crystal |

### 🛒 Trading
| Command | What it does |
|---|---|
| `/vendfind <item>` | Find vending machines in worlds you visited |
| `/fastvend [amount]` | Fast Vend: wrench a vending machine to buy |
| `/fastdrop`, `/fasttrash` | Drop / trash whole stacks without asking |

### 🌍 World
| Command | What it does |
|---|---|
| `/growscan [search]` | Blocks and floating items of the world |
| `/players` | Who is in the world |
| `/warp <world>` | Join a world |
| `/proxywarp` | Turn the proxy's `/warp` on or off |

### 👕 Visuals (only you see them)
| Command | What it does |
|---|---|
| `/clothes`, `/outfit [set]` | Visual clothes and saved outfits |
| `/name <name\|reset>`, `/title` | Visual name and titles |

---

## 🔒 What changes on your PC

To read the game's login traffic the proxy needs administrator rights. While
it runs it:

- 📜 trusts its own certificate in Windows (made once per PC, never shared);
- 🧭 points the Growtopia login addresses to itself in the `hosts` file.

Both are **removed again when the proxy closes** - also when the window is
closed, Windows shuts down or the proxy is ended in Task Manager. After a power
cut Windows restores the `hosts` file at the next start; the certificate is
removed the next time you open and close the proxy. A backup of your original
`hosts` file is kept next to it the first time.

---

## 🛠️ Troubleshooting

The window only shows short status messages. The full details are in
`C:\canopy-proxy\proxy.log` (and `proxy.prev.log` for the run before).

| Message | What to do |
|---|---|
| ❌ `Port 443 is used by another program` | Close other proxies, IIS or VPN tools that use HTTPS, then restart. |
| 🎮 The game no longer connects **without** the proxy | Open the newest version of the proxy once and close it again. |
| ❌ `Could not install the proxy certificate` | Start the proxy again as administrator. |
| ❌ `Could not redirect Growtopia to the proxy (hosts file)` | Your antivirus may block changes to the `hosts` file. Allow it. |
| ⏳ `Growtopia was not found on this PC` | Start the game yourself - the proxy waits for it. |
| ⏳ `The Growtopia server is not answering` | The game retries by itself. If it keeps happening, Growtopia may be down. |

Still stuck? Ask on [💬 Discord](https://discord.gg/pc5muVbG6c).

---

## 🧱 Building from source

**Requirements:** Windows 10/11 x64, Visual Studio 2022 (or newer) with
"Desktop development with C++", CMake 3.21+ and
[vcpkg](https://github.com/microsoft/vcpkg) (`VCPKG_ROOT` set).

```bat
cmake --preset x64-release -DCMAKE_TOOLCHAIN_FILE=%VCPKG_ROOT%\scripts\buildsystems\vcpkg.cmake
cmake --build --preset release
```

vcpkg installs a static OpenSSL (triplet `x64-windows-static`) and the C/C++
runtime is linked in, so the result is one self-contained exe.
`Library/enet.lib` is a prebuilt, Growtopia-patched ENet; it cannot be
replaced by the normal ENet package.


---

## 📄 Credits & license

- Based on [batutekoz77/GrowtopiaProxy](https://github.com/batutekoz77/GrowtopiaProxy) - MIT License, see [LICENSE](LICENSE).
- Third-party libraries (OpenSSL, ENet, cpp-httplib) and their licenses:
  [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md).

*For educational purposes only. This project is not affiliated with Growtopia or Ubisoft.*
