# Third-party software

CanopyProxy.exe contains the following libraries. Their license texts are
in the [`licenses/`](licenses) folder and must stay with every copy of the exe.

| Library | Version | Used for | License |
|---|---|---|---|
| [OpenSSL](https://www.openssl.org/) | 3.0.13 | HTTPS for `server_data.php` | Apache License 2.0 - [`licenses/OpenSSL-LICENSE.txt`](licenses/OpenSSL-LICENSE.txt) |
| [ENet](http://enet.bespin.org/) (Growtopia-patched fork, prebuilt `Library/enet.lib`) | 1.3.18 | game connection (UDP) | MIT - [`licenses/ENet-LICENSE.txt`](licenses/ENet-LICENSE.txt) |
| [cpp-httplib](https://github.com/yhirose/cpp-httplib) (`Library/HTTP`) | - | local HTTPS server | MIT - [`licenses/cpp-httplib-LICENSE.txt`](licenses/cpp-httplib-LICENSE.txt) |

The proxy itself is based on
[batutekoz77/GrowtopiaProxy](https://github.com/batutekoz77/GrowtopiaProxy)
(MIT, see [`LICENSE`](LICENSE)).
