# Проверка SVM-гостя на AMD-машине

Чек-лист для шага 1.5 роадмапа: физическая проверка AMD SVM-пути гипервизора (#X, sys/src/9/pc/devvmx.c) на реальном железе. Код SVM уже сверен с Linux asm/svm.h и QEMU; здесь - что сделать руками.

## 0. Что должно быть

- AMD-машина с CPU, поддерживающим SVM (любой с 2006 года и позже; для amdgpu-гостя лучше что-то свежее).
- В BIOS включён **SVM Mode** (AMD: в BIOS раздел Advanced, пункт CPU Configuration, там SVM; в некоторых прошивках называется "SVM Mode" или "AMD-V"). Без этого CPUID-бит виден, а `VMRUN` даст #UD.
- На этой машине - 9front/9days (гипервизор ядра живёт в ядре Plan 9; кроссбилд из Linux собирает только юзерland `6.vmx`).
- Вторая машина (или та же под Linux) для сборки гостя: дерево Linux и скрипты `guest/`.

## 1. Детект SVM на AMD-хосте

```
aux/cpuid 80000001
```
В ECX должен быть бит 2 (SVM). Дополнительно можно глянуть `aux/cpuid 8000000a` - это лист SVM-возможностей (NASID, TSC rate и т.д.).

Дальше просто запускаете гостя - детект происходит в run-loop (`svmdetect()` по CPUID Fn8000_0001:ECX.SVM) при первом VMRUN.

## 2. Сборка ядра 9days с SVM-путём

На AMD-машине в 9front/9days:
```
bind -a $sourceroot/sys/src/9/pc64 /sys/src/9/pc64   # если дерево не в /sys
cd /sys/src/9/pc64 && mk 'CONF=pc64' install          # штатная сборка ядра 9front
9fat:                                                  # скопировать 9pc64 в 9fat
```
Если сборка ядра на месте неудобна - сообщи, добавим автоматическую сборку ядра в crossbuild (сейчас там только `devvmx.c` как компиляционный тест).

## 3. Сборка гостя (Linux с bzImage и initramfs)

На любой Linux-машине:
```
git clone <ваш 9days> 9days && cd 9days
git clone --depth 1 https://kernel.org/.../linux <путь-к-linux>   # или свой styклад
LINUX=/путь/к/linux ./guest/mkkernel    # → guest/out/bzImage
./guest/mkramfs                          # → initramfs
```
`guest/kernel.cfg` - tinyconfig плюс минимум для virtio/9p/console. Скопируй `guest/out/bzImage` и initramfs на AMD-машину (например, через 9p или по сети).

## 4. Запуск гостя

```
bind -a '#x' /dev
6.vmx -M 1024 -c /dev/eia0 /dev/eia0 bzImage console=ttyS0 -m initramfs
```
- `-M` - память гостя; `-c` - мост UART в консоль хоста (вывод Linux виден сразу, без VGA);
- `-m initramfs` - модуль; для Linux-загрузки ksetup берёт первый модуль как initrd;
- для окна с VGA: добавить `-v` (или `-w vga`).

## 5. Что наблюдать и что считать результатом

| Наблюдение | Что это значит |
| --- | --- |
| Гость грузится, вывод в UART, потом shell initramfs | SVM-путь работает: VMRUN, #VMEXIT-декод, эмуляция CPUID/MSR/IOIO в юзерland |
| `vmrun failed` сразу при старте | SVM выключен в BIOS или CPUID-бит не виден - см. п.1 |
| Ядро хоста упало/зависло на первом VMRUN | скорее всего host save area/EFER.SVME не выставлены - пришли `/dev/kmesg` |
| «unknown svm exit #0xNN» в выводе хоста | новый exit-код, который юзерland ещё не эмулирует - это ожидаемо на этом этапе; пришли код и info1/info2 |
| Гость пишет в кадр, окно vmx показывает мусор | не SVM, а дисплейный путь (шаг 1.1) - отдельный отчёт |

Собери для отчёта: `/dev/kmesg` целиком с момента запуска гостя, первый «unknown svm exit», версию BIOS (SVM-настройка), модель CPU (`aux/cpuid 1`, оттуда family/model).

## 6. Известные упрощения на этом этапе

- Host save area per-CPU (`VmxMach.hsave`, MSR VM_HSAVE_PA пишется на каждом VMRUN - переживает миграцию процесса между ядрами).
- IOPM/MSRPM залиты единицами: перехватываются все порты и MSR - так нужно юзерland-эмулятору. Ранее битмапы были нулевыми, что на SVM означает «не перехватывать ничего» - IO и MSR уходили мимо гипервизора, исправлено.
- Перехваты VMCB: CPUID (0x7D), IOIO (0x7B), MSR (0x7C), HLT (0x78), VINTR (0x64), CR8 (чтение/запись), исключения #DB/#MC. Настоящие коды #VMEXIT разворачиваются в VT-x-номера; EXITINFO1/2 дают exitqualification и длину инструкции (для строкового IO длина достаётся мини-декодером по EPT).
- Инъекции идут через EVENTINJ (VMCB 0x60), rdmsr/wrmsr различаются по EXITINFO1[0].
- Гостевой local APIC теперь в ядре: MSR 0x1b и x2APIC 0x800-0x8ff не выходят в юзерland; CR8 транслируется в TPR; INIT/SIPI из ICR сбрасывают и будят второй vcpu.
- Строковый IOIO на AMD пока не проверялся на железе: если гость виснет на rep insb/outsb - пришли EXITINFO1/EXITINFO2 и RIP.

## 7. Мульти-vCPU на AMD

`echo spawn >'#x/0/ctl'` создаёт второй vcpu (свой VMCB и kproc на своём ядре); `echo 'ipi 0x632 0x1000000' >'#x/0/ctl'` шлёт ему startup-IPI. Подробные ожидания - в QEMU-TEST.md п.6. На AMD проверь заодно: VMRUN на двух ядрах одновременно с двумя разными VMCB и общий HSAVE на каждом CPU (VmxMach.hsave).
