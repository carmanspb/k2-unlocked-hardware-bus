<p align="center">
  <img src="https://raw.githubusercontent.com/carmanspb/k2-unlocked/main/assets/banner.png" alt="K2 Unlocked" width="830">
</p>

<p align="center">
  <a href="LICENSE"><img alt="License GPL-3.0" src="https://img.shields.io/badge/License-GPL--3.0-0969DA?style=flat"></a>
  &ensp;
  <a href="https://github.com/sponsors/carmanspb"><img alt="Sponsor on GitHub" src="https://img.shields.io/badge/Sponsor%20Me!-white?style=social&amp;logo=github"></a>
  &ensp;
  <a href="https://ko-fi.com/k2unlocked"><img alt="Support K2 Unlocked on Ko-fi" src="https://img.shields.io/badge/Ko--fi-white?logo=kofi&amp;logoColor=F16061&amp;style=social"></a>
</p>

### K2 Unlocked Hardware Bus

Hardware Bus is a native C service designed to manage shared peripheral communication for [K2 Unlocked](https://github.com/carmanspb/k2-unlocked) printers. It keeps the peripheral transport separate from Klipper's motion control and standard MCU communication.

This repository contains the native transport and its host tests.
[K2 Unlocked Platform Services](https://github.com/carmanspb/k2-unlocked-platform-services)
owns service lifecycle and deployed policy; Klipper owns the client.

## Developer reference

- [Architecture](docs/README.md)
- [Local IPC contract](docs/ipc.md)
- [Contributing](CONTRIBUTING.md)

## Affiliation

K2 Unlocked is an independent open-source project for Creality K2 printers. Creality has no affiliation with K2 Unlocked and does not endorse it. K2 Unlocked does not bundle proprietary Creality code, scripts, or binaries. The printer's controllers and MCUs continue to run the Creality firmware already installed on them.
