# Проверка 9days в QEMU

Гипервизор живёт в ядре и требует VT-x/SVM реального CPU, поэтому в QEMU нужна
вложенная виртуализация: KVM должен отдать VMX (Intel) или SVM (AMD) внутрь
гостя. Device-модели (virtio, IDE, VGA) от аппаратного бэкенда не зависят -
virtio 1.0 проверяется на любом хосте с VMX, SVM-путь ядра - на AMD-хосте.

## 1. Требования к хосту

- Linux с KVM. Nested-виртуализация: Intel - `kvm_intel nested=1`, AMD -
  `kvm_amd nested=1` (в новых ядрах включено по умолчанию). Проверка:
  `cat /sys/module/kvm_intel/parameters/nested` (или kvm_amd).
- Модуль не должен занят другим гипервизором.

## 2. Что положить рядом

1. Дистрибутивный ISO 9front (9front.org, файл вида `9front-*.iso`) - он
   станет системой-хостом: в его ядре уже есть devvmx.
2. FAT-образ с нашими бинарями (после `./scripts/crossbuild.sh`):

   ```
   dd if=/dev/zero of=tools.img bs=1M count=64
   mkfs.vfat tools.img
   mcopy -i tools.img toolchain/6.vmx toolchain/6.vmxgdb ::
   # и гостевые файлы из guest/out: bzImage, initramfs
   ```

3. Гость: `LINUX=/путь/к/linux ./guest/mkkernel && ./guest/mkramfs` -
   `guest/out/bzImage` и initramfs кладём в тот же tools.img.

## 3. Запуск QEMU

```
qemu-system-x86_64 \
  -enable-kvm -cpu host -smp 2 -m 2G \
  -drive file=9front.iso,media=cdrom -drive file=tools.img,format=raw \
  -netdev user,id=n -device virtio-net-pci,netdev=n \
  -display none -serial mon:stdio
```

- `-cpu host` прокидывает VMX (Intel) или SVM (AMD) внутрь - без него `#x`
  не заведётся.
- `-serial mon:stdio` даёт консоль 9front прямо в терминале; Ctrl-A x - выход.
- На AMD-хосте та же команда; внутри 9front `aux/cpuid 80000001` должен
  показывать бит 2 в ECX (SVM) - тогда ядро 9days пойдёт по VMRUN.

## 4. Внутри 9front (гость QEMU)

```
bind -a '#x' /dev          # если ошибка - устройство в этом ядре отсутствует
dossrv
mount /srv/dos /n/dos /dev/sdD0/data   # буква диска смотреть в /dev/sd*
/n/dos/6.vmx -M 512 -c /dev/eia0 /dev/eia0 /n/dos/bzImage console=ttyS0 -m /n/dos/initramfs
```

- `-c` мостит UART гостя в консоль - вывод Linux виден сразу, VGA не нужен.
- Linux-гость при наличии VERSION_1 автоматически пойдёт по modern virtio-pci
  (это и есть проверка шага 1.6): в выводе 9front не должно быть
  «unknown» сообщений от virtio, диск должен подняться через virtio-blk.

## 5. Что смотреть

| Наблюдение | Значение |
| --- | --- |
| Гость грузится, shell initramfs доступен по UART | virtio-blk/net/event idx/indirect работают на modern-пути |
| `vmerror: virtio device ... unknown ...` в выводе 9front | недоэмулированный регистр - прислать сообщение и адрес |
| Гость висит при старте virtio | modern-путь: прислать `/dev/kmesg` 9front и последние строки UART |
| На AMD-хосте в QEMU SVM недоступен | nested не включён на хосте (см. п.1) |

Запасной путь, если modern-путь где-то сломан: Linux-гость честно откатывается
на legacy - заведомо рабочую ветку (так же работает 9front-гость). Откат виден
по логу ядра Linux («virtio_blk using legacy transports» и т.п.).

## 6. Мульти-vCPU: ядерная часть

Второй vcpu заводится без перезапуска гостя. В другом окне 9front:

```
bind -a '#x' /dev
sleep 10; echo spawn >'#x/0/ctl'      # новый слот с vcpu 1 (номер см. в ls '#x')
cat '#x/1/status'
```

У нового слота свои ctl/regs/wait/map; карта памяти общая, поэтому
`echo -n spawn >.../ctl` после первого `go` ничего переразмечать не должна.
Проверки, которые имеет смысл гонять уже на работающем госте:

| Действие | Ожидание |
| --- | --- |
| `echo spawn >'#x/0/ctl'`; `ls '#x'` | появился новый слот, `cat '#x/N/status'` печатает init/ready |
| `echo 'go' >'#x/N/ctl'` без SIPI | vcpu стартует с нулевого состояния и сразу виснет на exit - это нормально, кода у него нет |
| `echo 'ipi 0x632 0x1000000' >'#x/0/ctl'` | startup-IPI на APIC id 1, вектор 0x32: `cat '#x/N/regs'` показывает `cs 3200 csbase 32000 pc 0` |
| `echo 'ipi 0x500 0x1000000' >'#x/0/ctl'` | INIT: сброс в real mode, `pc fff0 cs f000 csbase ffff0000` |
| гостевой Linux с `-smp 1` продолжает жить | x2APIC MSR-путь ядра не мешает BSP: таймер и EOI идут через ядро |

`ipi` принимает lo/hi из ICR-формата: lo несёт delivery mode в битах 10:8,
shorthand в 19:18, вектор в 7:0; hi несёт dest в битах 31:24. Startup-IPI -
mode 6 (`0x600 | vec`), INIT - mode 5 (`0x500`), fixed - mode 0.

Юзерland-обвязка (thread на vcpu, автозапуск AP при `-c2`) - следующий шаг,
поэтому ручной spawn из ctl - штатный способ проверки на этом этапе.
