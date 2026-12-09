# W6300 Linux SPI/QSPI Ethernet Driver

Raspberry Pi 5에서 W6300을 Linux 네트워크 인터페이스로 사용하는 외부 커널 모듈입니다.
[W5500_Driver](https://github.com/seok930927/W5500_Driver)의 **수신 데이터 일괄 수집 → 호스트 메모리에서 프레임 분리** 구조를 W6300에 적용했습니다.

**상태: 초기 구현, 실물 미검증.** Linux 6.12 헤더로 모듈 빌드와 프로토콜 경계 테스트를 확인했습니다. Raspberry Pi 5에서의 ARM64 빌드, QSPI 파형, DHCP 및 실제 송수신 성능은 아직 측정하지 않았습니다. 테스트 상세는 [검증 기록](docs/VALIDATION.md)을 참고하세요.

## 무엇을 만드는 드라이버인가?

```mermaid
flowchart TD
    A[Linux TCP/IP 및 애플리케이션] <--> B[W6300 MACRAW 네트워크 드라이버]
    B <--> C[Linux SPI API]
    C <--> D[RP1 SPI0 컨트롤러 및 DMA]
    D <--> E[W6300 이더넷]
```

- `w6300.ko`를 로드하고 장치를 등록하면 `eth1` 또는 `enx...` 등의 인터페이스가 생성됩니다. 실제 이름은 OS 정책에 따라 달라집니다.
- TCP/UDP/IPv4/IPv6는 **Linux 네트워크 스택**에서 처리합니다. W6300 TOE 소켓 API를 노출하는 드라이버가 아닙니다.
- QSPI는 RP1 하드웨어 SPI0를 사용합니다. 사용자 공간 `piolib`/PIO 프로그램은 사용하지 않습니다.
- 일반 SPI도 지원하며, DT의 TX/RX bus width가 둘 다 1이면 SPI, 둘 다 4이면 QSPI입니다. 실패 시 전송 방식을 임의로 바꾸지 않습니다.
- **기본값은 일반 SPI입니다.** 저장소 이름과 달리 QSPI는 QSPI overlay를 선택했을 때만 켜집니다.

## 구현 내용

| 항목 | 구현 |
|---|---|
| W6300 초기화 | Major CIDR `0x6100`, Minor CIDR2 `0x11` 확인, 소프트 리셋, MAC 설정 |
| MACRAW | 소켓 0 사용, RX 32 KiB / TX 32 KiB, 나머지 소켓 비활성화 |
| RX | 수신량 안정 읽기, 데이터 일괄 수집, RX_RD 캐시, 수신 공간 묶음 반환 |
| 프레임 분리 | 2바이트 PACKET INFO, 부분 헤더/프레임 보존, 길이 검증 |
| 링 버퍼 | 32 KiB 경계 분할, 16비트 RX/TX 포인터 순환 |
| TX | 단일 SEND 진행, SENDOK에서 통계 및 큐 재개, 짧은 프레임 패딩 |
| 인터럽트 | active-low INTn; 하드 IRQ에서는 SPI를 호출하지 않음 |
| 복구 | SPI 오류, 비정상 길이, 송신 타임아웃 시 재초기화 및 재시도 |
| 링크 | PHYSR 링크 상태 주기 확인, carrier 반영 |

VLAN/jumbo frame, checksum offload, TOE, suspend/resume 및 WOL은 이 버전의 지원 범위에 포함하지 않습니다. 최대 MTU는 1500입니다. 하드웨어 MAC 필터는 꺼 두고 Linux가 수신 프레임을 필터링합니다.

## Raspberry Pi 5 연결

아래 표는 BCM GPIO 번호입니다. W6300 모듈의 실제 핀 이름과 전원 요구사항을 확인하세요. 모듈의 HOST MODE 핀은 SPI 인터페이스로 설정해야 합니다.

| W6300 | Pi BCM GPIO | 헤더 물리 핀 |
|---|---:|---:|
| SCLK | 11 | 23 |
| CSn | 8 | 24 |
| QD0 / MOSI | 10 | 19 |
| QD1 / MISO | 9 | 21 |
| QD2 — QSPI에서 사용 | 1 | 28 |
| QD3 — QSPI에서 사용 | 0 | 27 |
| INTn | 25 | 22 |
| RSTn | 24 | 18 |
| GND | GND | 예: 20 |

GPIO0/1은 HAT EEPROM 용도로도 사용됩니다. 같은 선에 다른 장치가 연결되어 있으면 QSPI와 충돌할 수 있습니다. 신호는 3.3 V 기준이며 배선은 짧게 구성하세요. INTn 풀업과 리셋/전원 회로는 해당 모듈 회로도를 따릅니다.

기본 overlay는 RSTn 연결을 가정합니다. 외부 리셋 회로를 사용한다면 `overlays/w6300-rpi5-common.dtsi`에서 `reset-gpios`, reset pinctrl 참조 및 reset pin 노드를 제거한 후 다시 빌드하세요. IRQ/리셋 핀 변경 시 GPIO 속성과 pinctrl도 함께 수정해야 합니다.

## 빌드

Raspberry Pi에서 **실행 중인 커널과 일치하는 헤더**가 필요합니다.

```sh
sudo apt update
sudo apt install build-essential raspberrypi-kernel-headers device-tree-compiler
make KDIR=/lib/modules/$(uname -r)/build W=1
make overlays
make test
```

OS에 따라 헤더 패키지 이름은 `linux-headers-rpi-2712`일 수 있습니다. `/lib/modules/$(uname -r)/build`가 올바른 커널을 가리키는지 확인하세요. 빌드 머신의 `.ko`를 다른 아키텍처/커널의 Pi에 복사해서 사용하면 안 됩니다.

커널이 업데이트되면 `w6300.ko`도 새 커널 헤더로 다시 빌드하고 설치해야 합니다. DKMS 등록은 제공하지 않습니다.

## QSPI 컨트롤러 준비

**이 네트워크 모듈만 설치해도 RP1 QSPI 기능이 생기는 것은 아닙니다.** SPI0 컨트롤러 드라이버가 TX-quad, RX-quad와 아래의 연속 phase 전송을 지원해야 합니다.

현재 구현은 Espressif의 RP1 generic enhanced-message adapter와 다음 파형을 기준으로 합니다.

| phase | 전송 폭 | 길이 | 클럭 |
|---|---:|---:|---:|
| Instruction | 1 | 8 bits | 8 |
| Address | 4 | 16 bits | 4 |
| Dummy | 4 | 8 bits | 2 |
| Data | 4 | N bytes | 2 × N |

주소 2바이트와 dummy 1바이트를 하나의 **3바이트 quad address 전송**으로 구성합니다. 해당 adapter의 quad-write `WAIT_CYCLES` 제한을 피하면서 W6300의 dummy 클럭을 유지하기 위한 구성입니다. 실제 파형 검증이 필요합니다.

[컨트롤러 준비 방법](docs/RP1_QSPI.md)에 고정된 upstream 리비전과 빌드 절차를 정리했습니다. 기존 SPI 장치가 사용 중이면 컨트롤러 모듈을 교체하지 마세요. 컨트롤러 변경 후에는 해당 커널 업데이트 때 다시 빌드해야 합니다.

## 설치 및 시작

먼저 일반 SPI overlay로 장치 식별과 기본 통신을 확인하고, 컨트롤러 준비 후 QSPI overlay로 전환하는 순서를 권장합니다.

### 스크립트로 설치

Raspberry Pi 5에서 저장소를 받은 후 `install.sh`를 실행합니다. 빌드, 모듈/overlay 설치, `config.txt` 설정까지 한 번에 처리합니다.

```sh
git clone https://github.com/seok930927/linux_w6300_qspi_driver.git
cd linux_w6300_qspi_driver
bash install.sh
sudo reboot
```

| 명령 | 동작 |
|---|---|
| `bash install.sh` | 일반 SPI, 10 MHz로 설치 |
| `bash install.sh qspi` | QSPI로 설치 |
| `bash install.sh spi --speed 20000000` | 클럭 상한을 지정해 설치 |
| `bash install.sh --uninstall` | `config.txt` 항목, overlay, 모듈 제거 |
| `bash install.sh --help` | 옵션 설명 |

- 실행 후에는 **매번 재부팅**해야 적용됩니다.
- SPI ↔ QSPI 전환이나 속도 변경은 원하는 옵션으로 다시 실행하면 됩니다. `config.txt`에는 표시 주석으로 감싼 블록 하나만 남습니다.
- 빌드 도구와 커널 헤더가 없으면 `apt-get`으로 설치하므로 네트워크 연결이 필요합니다.
- `config.txt`는 처음 실행할 때 `config.txt.w6300.bak`로 백업합니다.
- `config.txt`에 직접 쓴 `dtoverlay=w6300-rpi5-...` 줄이 있으면 중복 적용을 막기 위해 중단합니다. 해당 줄을 지운 후 다시 실행하세요.
- `qspi`는 overlay만 QSPI로 바꿉니다. QD2/QD3 배선과 [컨트롤러 준비](docs/RP1_QSPI.md)는 직접 해야 하며, 준비되지 않은 상태에서는 probe가 실패합니다.
- 커널 업데이트 후에는 스크립트를 다시 실행해 모듈을 새로 빌드하세요.

재부팅 후 확인 방법은 아래 "재부팅 후"와 같습니다.

### 수동 설치

```sh
sudo make install
sudo install -m 644 overlays/w6300-rpi5-*.dtbo /boot/firmware/overlays/
```

`/boot/firmware/config.txt`에 다음 중 **하나만** 추가합니다. 구형 OS의 경로는 `/boot/config.txt`입니다.

```ini
# 일반 SPI: 컨트롤러 quad 패치 없이 먼저 확인
dtoverlay=w6300-rpi5-spi,speed=10000000

# QSPI: 위 SPI 줄을 제거하고, 컨트롤러 quad 지원을 준비한 후 사용
# dtoverlay=w6300-rpi5-qspi,speed=10000000
```

두 overlay는 SPI0를 독점하며 spidev0/1을 비활성화합니다. 기존 SPI0 overlay는 함께 사용하지 마세요. 기본 속도는 10 MHz이며 보드 검증 후 높이세요. 실제 동작 클럭은 컨트롤러에 의해 양자화됩니다.

재부팅 후:

```sh
sudo modprobe w6300
dmesg | grep -i w6300
ip -br link
ethtool -i eth1
sudo ip link set eth1 up
```

어느 모드로 붙었는지는 `dmesg`의 등록 메시지로 확인합니다.

```text
w6300 spi0.0: eth1: W6300 MACRAW, SPI 1-1-1, clock ceiling 10000000 Hz
w6300 spi0.0: eth1: W6300 MACRAW, QSPI 1-4-4, clock ceiling 10000000 Hz
```

`eth1`은 실제 생성된 이름으로 바꿉니다. DHCP는 NetworkManager/systemd-networkd 등 **현재 OS에서 사용하는 네트워크 관리자 하나**로 설정하세요. 예를 들어 NetworkManager 사용 환경에서는:

```sh
sudo nmcli device connect eth1
ip -br addr show eth1
```

기본 MAC은 DT에 지정하지 않으면 임의 생성됩니다. 고정 MAC이 필요하면 DT의 `local-mac-address`에 장치별 고유 주소를 지정하거나, 인터페이스가 내려간 상태에서 `ip link set ... address ...`로 설정하세요.

## 동작 확인

1. 일반 SPI에서 `6100:11` 식별, 링크 케이블 연결/분리, DHCP, ping을 확인합니다.
2. QSPI로 바꾼 후 CSn/SCLK/QD0~3을 측정합니다. Instruction 8 clocks + Address 4 clocks + Dummy 2 clocks와 데이터 순서를 확인합니다.
3. 양방향 iperf3, ARP, IPv6, 짧은 패킷, 연속 RX, 링 경계 통과를 확인합니다.
4. 반복적인 `ip link set down/up`, 모듈 해제/재로딩, 케이블 분리, SPI 오류 시 복구를 확인합니다.

실측 결과를 얻기 전에는 W5500 대비 속도 향상이나 QSPI 최대 안정 클럭을 단정하지 않습니다.

## 문제 해결

`dmesg | grep -i w6300`에 나오는 메시지별 원인입니다.

| 메시지 / 증상 | 원인 | 확인할 것 |
|---|---|---|
| `unexpected chip ID xxxx:xx (expected 6100:11)` | 칩 ID를 잘못 읽음 | 배선, 전원, 리셋, HOST MODE 핀, 클럭 속도. QSPI라면 컨트롤러의 phase/dummy 처리 |
| `controller needs both TX-quad and RX-quad support` | SPI0 컨트롤러가 quad 전송을 지원하지 않음 | [컨트롤러 준비](docs/RP1_QSPI.md)를 먼저 수행했는지 |
| `INTn interrupt is required` | DT에 인터럽트가 없음 | overlay 적용 여부, `interrupts` 속성 |
| 메시지 없이 probe 실패 (`-EINVAL`) | TX/RX bus width가 서로 다르거나 1/4가 아님, 또는 SPI 모드가 0/3이 아님 | DT의 `spi-tx-bus-width`, `spi-rx-bus-width`, `spi-cpol`/`spi-cpha` |
| 메시지 없이 probe 실패 (`-EMSGSIZE`) | 컨트롤러의 최대 전송 크기가 너무 작음 | 컨트롤러 드라이버의 전송/메시지 크기 제한 |
| `I/O or framing error N; resetting` | 동작 중 SPI 오류, 비정상 패킷 길이 또는 송신 타임아웃 | 반복되면 배선 길이, 클럭 속도, 전원 노이즈 |
| `using a random MAC; ...` | 오류 아님. DT에 MAC이 없어 임의 주소 사용 | 고정이 필요하면 `local-mac-address` 지정 |
| 아무 메시지도 없음 | 모듈이 로드되지 않았거나 overlay가 적용되지 않음 | `lsmod`, `config.txt`의 `dtoverlay` 줄, `.dtbo` 설치 위치 |

## 알려진 문제

코드 검토에서 확인했으며 아직 수정하지 않았습니다.

- **IRQ 마스크 경쟁.** 인터럽트 핸들러와 서비스 워커가 서로 다른 CPU에서 겹치면 마스크 플래그와 실제 IRQ 상태가 어긋날 수 있습니다. 이 경우 커널이 `Unbalanced enable for IRQ` 경고를 내고 INTn이 꺼진 채 남아, 드라이버가 1초(송신 대기 중에는 10 ms) 폴링으로만 동작합니다. 인터페이스를 down/up 해도 복구되지 않으며 모듈을 다시 로드해야 합니다.
- **TX 공간 부족 시 재초기화.** TX 버퍼 여유가 프레임보다 작으면 재시도하지 않고 칩을 재초기화합니다. 한 번에 한 프레임만 보내므로 실제로 발생할 가능성은 낮습니다.
- **TX는 프레임 단위 처리.** 프레임마다 SENDOK를 기다린 후 다음 프레임을 받습니다. RX와 달리 일괄 처리가 아니므로 송신 처리량이 수신보다 낮을 것으로 예상합니다.

## 출처

- [기존 W5500 일괄 수신 드라이버](https://github.com/seok930927/W5500_Driver)
- [기존 RPi5 PIO 실험 / iperf_TEST](https://github.com/seok930927/RPI5_PIO_TEST_example/tree/iperf_TEST)
- [W6300 Datasheet v1.0.2](https://docs.wiznet.io/assets/files/W6300_DS_V102E-1d6cfcc8dbe24107e15184b989b9428a.pdf)
- [WIZnet ioLibrary W6300](https://github.com/WIZnet/ioLibrary_Driver/tree/master/Ethernet/W6300)
- [Espressif RP1 QSPI 컨트롤러 구현](https://github.com/espressif/esp-hosted-linux/tree/55c186fb96b003489e204bcb1c760a189d2c0998/host/rpi5_spi_hd)

License: GPL-2.0-only.
