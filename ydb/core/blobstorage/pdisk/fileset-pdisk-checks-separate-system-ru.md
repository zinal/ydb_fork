# Инструкция: проверки FileSet PDisk на отдельной машине

Последовательный runbook для машины, на которой есть нужное железо, файловая система и права. Выполняйте шаги по порядку. Каждый шаг содержит цель, предусловия, точные команды и ожидаемый результат: признаки успеха и признаки провала.

Сборка и тесты: `./ya make --build relwithdebinfo`. Не добавляйте `-j`. Не делайте принудительную пересборку. Не правьте исходники во время компиляции.

## Что проверяется

- Репозиторий: `https://github.com/zinal/ydb_fork`
- PR реализации: https://github.com/zinal/ydb_fork/pull/74
- Ветка реализации: `cursor/fileset-pdisk-impl-c6f0`
- База этого rebase: `origin/main` `658a4489ee82d1a6e3b87cd27bcd2f393c74de78`
- Перед прогоном запишите фактический `git rev-parse HEAD` ветки. Команды диска ниже верны только для `ydbd`, собранного из этой ветки.
- Спецификация: https://github.com/zinal/ydb_fork/pull/72, ветка `cursor/fileset-pdisk-spec-cdcb`
- Уточнение спецификации: https://github.com/zinal/ydb_fork/pull/73

После rebase `EnableFileSetPDisk` имеет тег **450**. Тег 449 занят флагом `EnableCommitRetry`, который пришёл из `main`. В YAML имя флага по-прежнему `enable_file_set_pdisk`. Флаг по умолчанию выключен и охраняет только форматирование каталога.

После rebase локально прошли:

- `ydb/library/pdisk_io/ut` — 91 тест
- `ydb/core/blobstorage/pdisk/ut` — 440 тестов
- `TPDiskFileSet` — 8 тестов
- FileSet ASan — 8 тестов
- FileSet TSan — 8 тестов
- `ydb/core/blobstorage/nodewarden/ut` — 636 тестов
- `test_fileset_pdisk.py` — 2 прошли, 1 пропущен

Локальный агент работал на Linux с 4 CPU, 15 ГиБ RAM, без KVM, на ext4, без loop-mount от root и без реальных SATA/NVMe. CI в той конфигурации не запускался. Формат на диске не фиксировать, пока не измерен эксперимент 8 ГиБ.

Открытые вопросы Q1, Q2, Q4, Q5, Q7, Q9, Q11 и Q12–Q15 остаются на документированных значениях по умолчанию.

Файлы спецификации:

- `ydb/core/blobstorage/pdisk/fileset-pdisk-spec.md`
- `ydb/core/blobstorage/pdisk/fileset-pdisk-review-remarks.md`
- `ydb/core/blobstorage/pdisk/fileset-pdisk-small-installations-review.md`

Эти три файла лежат на ветке спецификации, не на ветке реализации.

## Общий признак успеха команд `ya make`

Для любой команды `./ya make --build relwithdebinfo -tA ...`:

- успех: код выхода `0`, в конце `Ok`, нет `FAIL`, `CRASHED` и `Failed`
- провал: ненулевой код выхода, `FAIL`, `CRASHED`, `Failed`, sanitizer-отчёт или зависание

Если тест упал, смотрите `test-results` рядом с целью. Для длинного вывода используйте `2>&1 | tail`.

Имена для `-F` описаны в `ydb/agents/TESTS.md`:

- C++: `TMySuite::MyTest`; `TMySuite` запускает весь suite
- Python: `test_foo.py::TestClass::test_bar[param]`; `test_foo.py` запускает весь модуль
- список имён: `./ya make -t <folder> -L`

Санитайзерные цели `pdisk/ut`, `ut_blobstorage` и часть functional при `SANITIZER_TYPE` становятся `SIZE(LARGE)`. Их нет в матрице `small,medium`. Для них нужен `-tA` без ограничения размера или `--test-size large`.

Признак провала sanitizer: любой отчёт `ERROR: AddressSanitizer`, `WARNING: ThreadSanitizer` или `MemorySanitizer`, даже если unittest написал `GOOD`.

---

## Шаг 1. Подготовка отдельной машины и дерева

**Цель.** Получить дерево ветки `cursor/fileset-pdisk-impl-c6f0`, проверить машину и собрать `ydbd`/`ydb` из этого дерева.

**Предусловия.** Linux, `git`, `ya`, компилятор из поставки `ya`. Для полной матрицы лучше десятки ГиБ свободного места; CI для coredump резервирует ещё 100 ГиБ. Для loop, XFS, `dm-log-writes` и части functional нужен root. Каталоги FileSet должны поддерживать `O_DIRECT`. ramfs не подходит. tmpfs допустим только если ядро даёт `O_DIRECT`.

**Команды.**

```bash
uname -a
nproc
free -h
findmnt -no FSTYPE,TARGET,OPTIONS /
df -T .
lsblk -d -o NAME,ROTA,TYPE,SIZE,MODEL
cat /sys/block/*/queue/fua
ls /dev/kvm

git clone https://github.com/zinal/ydb_fork.git
cd ydb_fork
git fetch origin main cursor/fileset-pdisk-impl-c6f0 cursor/fileset-pdisk-spec-cdcb
git checkout --detach origin/cursor/fileset-pdisk-impl-c6f0
git rev-parse HEAD
git merge-base HEAD origin/main
git rev-parse origin/main

grep -n 'EnableCommitRetry\|EnableFileSetPDisk' ydb/core/protos/feature_flags.proto
grep -n 'IsFileSetDirectory\|ObliterateFileSet' ydb/core/blobstorage/pdisk/blobstorage_pdisk_tools.cpp
grep -n 'TToolsCommand\|"tools"' ydb/core/driver_lib/cli_utils/cli_cmds_root.cpp

./ya make --build relwithdebinfo ydb/apps/ydbd ydb/apps/ydb
```

Не используйте заранее собранный `ydbd` из другого каталога, например `./src/ydb-server/.../ydbd`, пока шаг 1.1 не подтвердит, что это тот же бинарник с FileSet.

**Ожидаемый результат.**

- успех: `HEAD` принадлежит `origin/cursor/fileset-pdisk-impl-c6f0`; в `feature_flags.proto` есть `EnableCommitRetry = 449` и `EnableFileSetPDisk = 450`; в `blobstorage_pdisk_tools.cpp` есть `IsFileSetDirectory` и `ObliterateFileSet`; в `cli_cmds_root.cpp` есть команда `tools`; сборка `ydbd` и `ydb` заканчивается без ошибки
- провал: дерево не с этой ветки, нет FileSet-обработчика каталога, нет команды `tools`, ошибка сборки, нет `ya`, мало места на диске

Запишите: ОС, ядро, CPU, RAM, ФС корня, наличие KVM, `queue/fua` дисков, `HEAD`.

---

## Шаг 1.1. Проверка, что этот `ydbd` умеет FileSet-каталог

**Цель.** До любой команды `obliterate`/`format`/`info`/`metadata` убедиться, что запускаемый бинарник собран из ветки реализации и принимает каталог. Флаг `EnableFileSetPDisk` для CLI не нужен: он охраняет только форматирование при старте PDisk.

**Предусловия.** Шаг 1 завершён. Бинарник: `./ydb/apps/ydbd/ydbd` из только что собранного дерева. Каталог проверки лежит на ext4 или XFS.

**Команды.**

```bash
YDBD=./ydb/apps/ydbd/ydbd
"$YDBD" --help
"$YDBD" tools disk --help
"$YDBD" tools disk obliterate --help

# Отрицательная проверка чужого или старого бинарника:
# если команда ниже печатает Unknown command 'tools', этот ydbd не подходит.
# Не вызывайте после этого obliterate на каталоге.

PROBE="$(pwd)/fileset-cli-probe"
mkdir -p "$PROBE"
findmnt -no FSTYPE,TARGET "$PROBE"
# ФС должна быть ext4 или xfs. На tmpfs/ramfs obliterate каталога откажется.
"$YDBD" tools disk obliterate "$PROBE"
ls -la "$PROBE"
rm -rf "$PROBE"
```

Канонические команды этого head:

```bash
ydbd tools disk obliterate <PATH>
ydbd tools disk format --guid <NUM> --main-key <NUM> --disk-size 8G --physical-chunk-size 32M <PATH>
ydbd tools disk info --main-key <NUM> <PATH>
ydbd tools disk metadata read --main-key <NUM> <PATH>
ydbd tools disk metadata write --main-key <NUM> ... <PATH>
```

`tools disk metadata` скрыта в справке, но вызывается. `disk info` и `disk format` без `--main-key` завершаются ошибкой `missing main-key param`. `disk format` без `--guid` тоже не запускается.

Скрытый старый путь `ydbd admin bs disk obliterate` на этом head вызывает тот же `ObliterateDisk`. На бинарнике без FileSet он открывает путь как файл и падает с `Is a directory`. Не используйте `admin bs disk ...` как основную команду runbook.

**Ожидаемый результат.**

- успех: `--help` показывает `tools`; `tools disk --help` показывает `obliterate`, `format`, `info`; пробный `obliterate` на пустом каталоге создаёт файл `unformatted` и код выхода `0`
- провал: `Unknown command 'tools'` — бинарник старый или чужой, в нём нет CLI этой ветки; `Error 21: Is a directory` / `can't open "... " with mode RdWr` — бинарник открывает каталог как файл и не содержит FileSet-обработчик. В обоих случаях остановитесь и пересоберите `ydbd` из ветки реализации. Не продолжайте шаги с каталогами

---

## Шаг 2. Подготовка каталога FileSet и проверка `O_DIRECT`

**Цель.** Подготовить каталог так, как этого требует FileSet, и убедиться, что файловая система даёт `O_DIRECT`.

**Предусловия.** Шаги 1 и 1.1 завершены успешно. Каталог лежит на ext4 или XFS. Есть право создать каталог и вызвать `./ydb/apps/ydbd/ydbd tools disk obliterate`. Для `format` с размером по умолчанию 8 ГиБ нужно свободное место под `system`, `metadata` и `log`. Это технический минимум, не рабочий размер.

**Команды.**

```bash
YDBD=./ydb/apps/ydbd/ydbd
MAIN_KEY=1
sudo mkdir -p /var/lib/ydb/pdisk1
sudo chown "$(whoami)" /var/lib/ydb/pdisk1
"$YDBD" tools disk obliterate /var/lib/ydb/pdisk1
ls -la /var/lib/ydb/pdisk1
# После obliterate каталог ещё не отформатирован: format info появится только после format или первого старта с флагом.
# Не вызывайте disk info на одном только unformatted и не считайте отказ чтения формата провалом obliterate.
"$YDBD" tools disk format --guid 1001 --main-key "$MAIN_KEY" --disk-size 8G --physical-chunk-size 32M /var/lib/ydb/pdisk1
"$YDBD" tools disk info --main-key "$MAIN_KEY" /var/lib/ydb/pdisk1
"$YDBD" tools disk metadata read --main-key "$MAIN_KEY" --json /var/lib/ydb/pdisk1
# До первого старта кластера metadata может быть пустой: команда печатает {} и завершается с кодом 0.

python3 - <<'PY'
import os
path = "/var/lib/ydb/pdisk1/odirect-probe"
fd = os.open(path, os.O_CREAT | os.O_RDWR | os.O_DIRECT)
os.close(fd)
os.unlink(path)
print("O_DIRECT ok")
PY
```

Пример конфигурации для последующих кластерных шагов:

```yaml
feature_flags:
  enable_file_set_pdisk: true
host_configs:
- host_config_id: 1
  drive:
  - path: /var/lib/ydb/pdisk1
    type: SSD
    expected_slot_count: 2
    pdisk_config:
      file_set:
        logical_size: 10737418240
```

`expected_slot_count` для каталога обязателен. `expected_slot_size` и `max_slots` для каталога в v1 отвергаются. Уже отформатированный FileSet открывается и при выключенном флаге.

Текущая реализация открывает файлы FileSet с `O_DIRECT | O_SYNC`. Полей `sync_mode` и `chunk_prepare` в `TFileSetConfig` на этом head нет.

**Ожидаемый результат.**

- успех: после `obliterate` есть `unformatted` и каталог `data`; `format` создаёт `system`, `metadata`, `log`; `disk info --main-key` печатает `FormatFlags` с `FormatFlagFileSet`; `metadata read --json` печатает JSON или `{}`; скрипт печатает `O_DIRECT ok`
- провал: `Unknown command 'tools'`; `Is a directory`; нет `unformatted`; `missing main-key param`; `O_DIRECT` даёт `EINVAL`; obliterate на не-ext4/не-XFS должен отказаться. Пустой каталог без `system` и без `unformatted` позже должен дать ошибку открытия и не форматироваться

---

## Шаг 3. Уже прошедшая локальная регрессия после rebase

**Цель.** Повторить на отдельной машине тот же набор, который прошёл после rebase, и зафиксировать те же счётчики.

**Предусловия.** Шаг 1 завершён. Обычная машина для unit-тестов. Для `pdisk/ut` без sanitizer цель medium. Functional FileSet требует собранный `ydbd` через harness.

**Команды.**

```bash
./ya make --build relwithdebinfo -tA ydb/library/pdisk_io/ut 2>&1 | tail
./ya make --build relwithdebinfo -tA ydb/core/blobstorage/pdisk/ut 2>&1 | tail
./ya make --build relwithdebinfo -tA ydb/core/blobstorage/pdisk/ut -F '*TPDiskFileSet*' 2>&1 | tail
./ya make --build relwithdebinfo --sanitize=address -tA ydb/core/blobstorage/pdisk/ut -F '*TPDiskFileSet*' 2>&1 | tail
./ya make --build relwithdebinfo --sanitize=thread  -tA ydb/core/blobstorage/pdisk/ut -F '*TPDiskFileSet*' 2>&1 | tail
./ya make --build relwithdebinfo -tA ydb/core/blobstorage/nodewarden/ut 2>&1 | tail
./ya make --build relwithdebinfo -tA ydb/tests/functional/blobstorage -F 'test_fileset_pdisk.py' 2>&1 | tail
```

Ожидаемые тесты `TPDiskFileSet`: `FormatAndStart`, `FormatInfoReadsLayout`, `TruncatedSystemRefusesFormatInfo`, `ObliterateLeavesReadableUnformatted`, `DirectoryLockHeldWhileRunning`, `BrokerNeverPromisesMoreThanFreeSpace`, `PoolDampingMovesOnlyOnTwoStepsUp`, `WhiteboardReportsEffectivePool`.

**Ожидаемый результат.**

- успех: `pdisk_io/ut` — 91 тест, `Ok`; `pdisk/ut` — 440 тестов, `Ok`; `TPDiskFileSet` — 8 тестов, `Ok`; ASan FileSet — 8 тестов, `Ok`, нет `ERROR: AddressSanitizer`; TSan FileSet — 8 тестов, `Ok`, нет `WARNING: ThreadSanitizer`; `nodewarden/ut` — 636 тестов, `Ok`; `test_fileset_pdisk.py` — 2 passed и 1 skipped
- провал: другой счётчик тестов, любой `FAIL`/`CRASHED`, sanitizer-отчёт, skip не у `test_fileset_directory_is_not_yet_a_cluster_pdisk`, падение `TestFileSetPDiskCluster::test_default_cluster_still_starts_on_file_pdisks`

До фазы 5 один skip у `test_fileset_directory_is_not_yet_a_cluster_pdisk` допустим: harness всё ещё создаёт файловые PDisk. После фазы 5 этот skip уже не успех.

Не переходите к пропущенным проверкам, пока этот шаг не зелёный. Иначе последующий провал нельзя отделить от поломки rebase.

---

## Шаг 4. Повтор flake `WilsonTrace.LogWriteChunkWriteChunkRead`

**Цель.** Отличить случайный шум от устойчивого падения регрессии PDisk. До rebase один полный прогон `pdisk/ut` упал на этом тесте; три изолированных повтора прошли. После rebase полный `pdisk/ut` на 440 тестов прошёл, но повтор всё равно нужен на отдельной машине.

**Предусловия.** Шаг 3 завершён. Отдельное железо не нужно.

**Команды.**

```bash
./ya make --build relwithdebinfo -tA ydb/core/blobstorage/pdisk/ut -F 'WilsonTrace.LogWriteChunkWriteChunkRead' --test-retries 20 2>&1 | tail
./ya make --build relwithdebinfo -tA ydb/core/blobstorage/pdisk/ut 2>&1 | tail
```

**Ожидаемый результат.**

- успех: 20 повторов заканчиваются `Ok`; полный `pdisk/ut` снова даёт 440 тестов и `Ok`
- провал: любой повтор `FAIL` или `CRASHED`. Это открытый дефект. Его нельзя списывать на FileSet без лога. Успех FileSet этот flake не закрывает

---

## Шаг 5. Полная матрица CI `ydb/`

**Цель.** Закрыть пункты матрицы репозитория, которые относятся к этой реализации и не входили в локальный прогон: `ydb/` small+medium, sanitizer-пресеты, large, compatibility job, stress, неполная регрессия B1.

**Предусловия.** Машина уровня CI runner: много CPU и RAM. Для `ut_blobstorage` нужно 32 ГиБ RAM. Для `ydb/tests/functional/config` в `ya.make` указано `ram:32 cpu:32`. `ut_bscontroller` требует `network:full`. На 4 CPU / 15 ГиБ полный `ydb/` не запускайте.

### Шаг 5.1. PR-check: `ydb/` small+medium, `relwithdebinfo`

**Цель.** Повторить `.github/workflows/pr_check.yml`: цель `ydb/`, размер `small,medium`, пресет `relwithdebinfo`.

**Предусловия.** Шаг 3 зелёный. Машина тянет полный `ydb/` small+medium.

**Команды.**

```bash
./ya make --build relwithdebinfo -tA --test-size small --test-size medium ydb/ 2>&1 | tail
```

**Ожидаемый результат.**

- успех: код выхода `0`, нет упавших suite. Пропуск large-тестов на этом шаге ожидаем: их закрывает шаг 5.3
- провал: любой `FAIL`/`CRASHED`/`Failed`, ненулевой код выхода

### Шаг 5.2. Ночная матрица small+medium: ASan, TSan, MSan

**Цель.** Повторить `.github/workflows/regression_run_small_medium.yml`: `ydb/`, `small,medium`, пресеты `relwithdebinfo`, `release-asan`, `release-tsan`, `release-msan`. CI для sanitizer собирает `--build release --sanitize=...`. На этой машине по правилам проекта оставляйте `--build relwithdebinfo` и добавляйте `--sanitize=...`.

**Предусловия.** Отдельная сборка на каждый sanitizer. Не смешивайте sanitizer и обычную сборку в одном прогоне. Для sanitizer `ut_blobstorage` требует 32 ГиБ RAM и становится large. На PR sanitizer-пресеты включаются метками `run-tsan-tests`, `run-msan-tests` или `run-sanitizer-tests`. ASan в текущем `pr_check.yml` в матрицу PR не входит; он входит в ночные regression.

**Команды.** Сначала цели FileSet и общие хуки:

```bash
./ya make --build relwithdebinfo --sanitize=address -tA ydb/library/pdisk_io/ut
./ya make --build relwithdebinfo --sanitize=thread  -tA ydb/library/pdisk_io/ut
./ya make --build relwithdebinfo --sanitize=memory  -tA ydb/library/pdisk_io/ut

./ya make --build relwithdebinfo --sanitize=address -tA ydb/core/blobstorage/pdisk/ut
./ya make --build relwithdebinfo --sanitize=thread  -tA ydb/core/blobstorage/pdisk/ut
./ya make --build relwithdebinfo --sanitize=memory  -tA ydb/core/blobstorage/pdisk/ut

./ya make --build relwithdebinfo --sanitize=address -tA ydb/core/blobstorage/nodewarden/ut
./ya make --build relwithdebinfo --sanitize=thread  -tA ydb/core/blobstorage/nodewarden/ut
./ya make --build relwithdebinfo --sanitize=memory  -tA ydb/core/blobstorage/nodewarden/ut

./ya make --build relwithdebinfo --sanitize=address -tA ydb/core/blobstorage/ut_blobstorage
./ya make --build relwithdebinfo --sanitize=thread  -tA ydb/core/blobstorage/ut_blobstorage
./ya make --build relwithdebinfo --sanitize=memory  -tA ydb/core/blobstorage/ut_blobstorage
```

Затем полный `ydb/`, если машина тянет ночную матрицу:

```bash
./ya make --build relwithdebinfo --sanitize=address -tA --test-size small --test-size medium ydb/
./ya make --build relwithdebinfo --sanitize=thread  -tA --test-size small --test-size medium ydb/
./ya make --build relwithdebinfo --sanitize=memory  -tA --test-size small --test-size medium ydb/
```

После этого отдельно large sanitizer-цели шага 5.3, потому что `pdisk/ut` под sanitizer — large.

**Ожидаемый результат.**

- успех: `Ok` и нет sanitizer-отчётов. Ложные гонки libaio `io_submit`/`io_getevents` уже закрыты теми же аннотациями, что у блочного бэкенда
- провал: sanitizer-отчёт или новая гонка в FileSet

### Шаг 5.3. Large: `ydb/` без compatibility

**Цель.** Повторить `.github/workflows/regression_run_large.yml`: `ydb/`, размер `large`, пресеты `relwithdebinfo` и `release-asan`, blacklist `ydb/tests/compatibility*`.

**Предусловия.** Linux. `ut_pdiskfit` не запускайте в DEBUG: там часть тестов пропускается. Для `test_pdisk_metadata_cli.py` нужен `sudo -n`, если процесс не root.

К FileSet относятся как минимум:

- `ydb/core/blobstorage/ut_pdiskfit/ut` — large, только Linux, не DEBUG
- `ydb/tests/functional/config` — large
- sanitizer-варианты `pdisk/ut` и `ut_blobstorage`
- `ydb/tests/functional/blobstorage` под TSan — large

**Команды.**

```bash
./ya make --build relwithdebinfo -tA --test-size large ydb/core/blobstorage/ut_pdiskfit/ut
./ya make --build relwithdebinfo -tA ydb/core/blobstorage/ut_pdiskfit/ut
./ya make --build relwithdebinfo -tA ydb/tests/functional/config
./ya make --build relwithdebinfo --sanitize=address -tA --test-size large ydb/
./ya make --build relwithdebinfo -tA --test-size large ydb/
```

**Ожидаемый результат.**

- успех: `Ok`
- провал: `FAIL`/`CRASHED`; прогон `ut_pdiskfit` в DEBUG large не закрывает

### Шаг 5.4. Compatibility как отдельный CI job

**Цель.** Учесть `.github/workflows/regression_run_compatibility.yml`. Сами команды — шаг 8.

**Предусловия.** Сеть до хранилища релизных бинарников.

**Команды.**

```bash
./ya make --build relwithdebinfo -tA ydb/core/blobstorage/pdisk/ut -F '*PDiskCompatibilityInfo*'
./ya make --build relwithdebinfo -tA ydb/tests/compatibility
./ya make --build relwithdebinfo --sanitize=address -tA ydb/tests/compatibility
```

Полный набор compatibility — шаг 8.

**Ожидаемый результат.**

- успех: команды шага 8 заканчиваются `Ok`; `PDiskCompatibilityInfo` проходит
- провал: ошибка скачивания релизного бинарника, `FAIL` или `CRASHED`

### Шаг 5.5. Stress

**Цель.** Проверить, что общая серверная сборка выдерживает stress на файловом кластере. Для FileSet этот шаг станет содержательным после появления каталогов в harness.

**Предусловия.** Собранный harness. Сейчас stress поднимает обычный файловый кластер.

**Команды.**

```bash
./ya make --build relwithdebinfo -tA ydb/tests/stress/ --test-param stress_default_duration=180 --test-param stress_default_erasure=MIRROR_3_DC
```

**Ожидаемый результат.**

- успех: `Ok`
- провал: падение на файловом кластере — регрессия общей сборки

### Шаг 5.6. Регрессия blobstorage B1, закрытая локально не целиком

**Цель.** Прогнать спецификацию B1: все suite в `pdisk/ut`, `pdisk_io/ut`, `ut_blobstorage`, `ut_vdisk*`, `nodewarden/ut`, `bscontroller/ut*` на бэкенде по умолчанию. После rebase полностью прошли `pdisk/ut`, `pdisk_io/ut` и `nodewarden/ut`. Полный `ut_blobstorage`, `ut_vdisk`, `ut_vdisk2`, `ut_vdisk_io` в список прошедшего после rebase не входят.

**Предусловия.** Шаг 3 зелёный. Для `ut_blobstorage` нужно 32 ГиБ RAM. Для shred нужна отдельная сборка с `-DYDB_ENABLE_PDISK_SHRED=yes`.

**Команды.**

```bash
./ya make --build relwithdebinfo -tA ydb/core/blobstorage/pdisk/ut
./ya make --build relwithdebinfo -tA ydb/library/pdisk_io/ut
./ya make --build relwithdebinfo -tA ydb/core/blobstorage/ut_blobstorage
./ya make --build relwithdebinfo -tA ydb/core/blobstorage/ut_blobstorage/ut_oos
./ya make --build relwithdebinfo -tA ydb/core/blobstorage/ut_vdisk
./ya make --build relwithdebinfo -tA ydb/core/blobstorage/ut_vdisk2
./ya make --build relwithdebinfo -tA ydb/core/blobstorage/ut_vdisk_io
./ya make --build relwithdebinfo -tA ydb/core/blobstorage/nodewarden/ut
./ya make --build relwithdebinfo -tA ydb/core/mind/bscontroller/ut
./ya make --build relwithdebinfo -tA ydb/core/mind/bscontroller/ut_bscontroller
./ya make --build relwithdebinfo -tA ydb/core/blobstorage/vdisk/repl/ut
./ya make --build relwithdebinfo -tA ydb/core/blobstorage/vdisk/syncer/ut
./ya make --build relwithdebinfo -tA ydb/core/blobstorage/vdisk/synclog/ut_real_pdisk
./ya make --build relwithdebinfo -tA ydb/core/blobstorage/ut_pdiskfit/ut
./ya make --build relwithdebinfo -DYDB_ENABLE_PDISK_SHRED=yes -tA ydb/core/blobstorage/pdisk/ut -F 'ShredPDisk*'
./ya make --build relwithdebinfo -tA ydb/core/blobstorage/pdisk/ut -F 'TPDiskFileSet*' --test-retries 50
```

**Ожидаемый результат.**

- успех: каждая команда заканчивается `Ok`. Отличие от сегодняшнего блочного PDisk допустимо только для пунктов спецификации 15.2. Shred без `-DYDB_ENABLE_PDISK_SHRED=yes` этот набор не запускает
- провал: любой `FAIL`/`CRASHED`; изменение поведения блочного PDisk вне списка 15.2

Существующие suite `TPDiskTest`, `TYardTest`, `TPDiskRaces`, `TPDiskLogRestart`, `ReadOnlyPDisk` сейчас идут на файле или SectorMap. `UseFileSet` включает только `TPDiskFileSet`. Прогон I1 «те же suite на FileSet» станет возможен, когда появится параметр бэкенда T1. До этого B1 закрывает только путь по умолчанию.

---

## Шаг 6. Функциональные тесты FileSet, включая пропущенный кейс

**Цель.** Прогнать functional blobstorage и зафиксировать текущий skip. После фазы 5 закрыть F1–F9.

**Предусловия сейчас.** Собранный `ydbd`. Для functional blobstorage без sanitizer: `cpu:2`, `SIZE(MEDIUM)`. Под sanitizer: `ram:32 cpu:4`; TSan делает suite large. `test_pdisk_metadata_cli.py` — large, `ram:32 cpu:32`.

**Почему кейс пропущен.** В `ydb/tests/functional/blobstorage/test_fileset_pdisk.py` кейс `test_fileset_directory_is_not_yet_a_cluster_pdisk` делает `pytest.skip`: harness всё ещё создаёт файловые PDisk (`tempfile.NamedTemporaryFile(...suffix=".data")` или путь внутри `YDB_PDISKS_DIRECTORY`). Кластерный bootstrap FileSet — фаза 5: пути-каталоги, YAML, флаг `enable_file_set_pdisk`.

### Шаг 6.1. Текущий functional-прогон

**Цель.** Повторить уже известный результат и прогнать соседние functional-тесты PDisk.

**Предусловия.** Шаг 3 зелёный.

**Команды.**

```bash
./ya make --build relwithdebinfo -tA ydb/tests/functional/blobstorage -F 'test_fileset_pdisk.py'
./ya make --build relwithdebinfo -tA ydb/tests/functional/blobstorage
./ya make --build relwithdebinfo -tA ydb/tests/functional/blobstorage -F 'test_self_heal.py'
./ya make --build relwithdebinfo -tA ydb/tests/functional/blobstorage -F 'test_pdisk_format_info.py'
./ya make --build relwithdebinfo -tA ydb/tests/functional/config -F 'test_pdisk_metadata_cli.py'
./ya make -t ydb/tests/functional/blobstorage -L
```

**Ожидаемый результат.**

- успех сейчас: 2 passed и 1 skipped; skip только у `test_fileset_directory_is_not_yet_a_cluster_pdisk`; `TestFileSetPDiskCluster::test_default_cluster_still_starts_on_file_pdisks` проходит; полный `blobstorage` functional заканчивается `Ok`
- провал: любой другой skip или fail в `test_fileset_pdisk.py`; падение соседних functional-тестов

### Шаг 6.2. После появления FileSet в harness

**Цель.** Закрыть F1–F9. Skip больше не является успехом.

**Предусловия.** Harness создаёт каталоги, YAML принимает directory path, флаг `enable_file_set_pdisk` доступен. Каталоги подготовлены шагом 2.

**Команды.**

```bash
./ya make --build relwithdebinfo -tA ydb/tests/functional/blobstorage -F 'test_fileset_pdisk.py'
YDBD=./ydb/apps/ydbd/ydbd
MAIN_KEY=1
"$YDBD" tools disk obliterate /var/lib/ydb/pdisk1
"$YDBD" tools disk format --guid 1001 --main-key "$MAIN_KEY" --disk-size 8G --physical-chunk-size 32M /var/lib/ydb/pdisk1
"$YDBD" tools disk info --main-key "$MAIN_KEY" /var/lib/ydb/pdisk1
"$YDBD" tools disk metadata read --main-key "$MAIN_KEY" --json /var/lib/ydb/pdisk1
```

Сценарии:

| ID | Что проверить | Успех |
|---|---|---|
| F1 | Bootstrap конфигурации V1 и V2 из подготовленных каталогов | База доступна |
| F2 | Каталог не подготовлен, отсутствует, чужой владелец, symlink вместо файлов, неподдерживаемая ФС, нет `O_DIRECT` | Явная ошибка за секунды, ничего не отформатировано, другие PDisk работают |
| F3 | `obliterate`, `format`, `info` на пустом, чужом, подготовленном, полуформатированном, отформатированном, полуobliterate и работающем каталоге, и на каталоге с `lost+found` | Отказ там, где команда уничтожила бы чужие или живые данные; иначе старые файлы исчезли, место свободно; полуobliterate остаётся открытой ошибкой, пока команду не повторят |
| F4 | Rolling restart под нагрузкой | Ошибки не больше обычного рестарта |
| F5 | Перенос VDisk между блочным PDisk и FileSet в обе стороны | Данные целы |
| F6 | Потеря PDisk, замена и репликация (`test_self_heal.py`) | Избыточность восстановлена |
| F7 | Копия остановленного PDisk рекомендуемыми и обычными опциями `cp`, затем старт | Работает; потерянные резервы чинятся |
| F8 | CLI metadata на подготовленном и отформатированном каталоге | Тот же результат, что для файла |
| F9 | Флаг выключен: существующий FileSet, подготовленный каталог, доступ к metadata. Затем флаг включить и перезапустить PDisk | Первый открывается с предупреждением, второй не форматируется и сообщает причину, третий работает. После рестарта второй форматируется |

`tools disk format` сначала делает те же шаги, что `obliterate`. На кластере с одной нодой перед obliterate сохранить metadata: `tools disk metadata read --main-key ...`, затем `obliterate`, затем `tools disk metadata write --main-key ...`, и только потом старт.

Пока harness не умеет каталоги, F1–F9 можно пройти ручным кластером `ydbd` на подготовленных каталогах. Это не замена CI functional.

```bash
for i in 1 2 3; do
  sudo mkdir -p /var/lib/ydb/pdisk$i
  sudo chown "$(whoami)" /var/lib/ydb/pdisk$i
  ./ydb/apps/ydbd/ydbd tools disk obliterate /var/lib/ydb/pdisk$i
done
# конфиг: пути — каталоги, enable_file_set_pdisk: true, expected_slot_count задан
./ydb/apps/ydbd/ydbd server --yaml-config cfg.yaml
./ydb/apps/ydb/ydb -e grpc://127.0.0.1:2135 -d /Root/db scheme ls
```

**Ожидаемый результат.**

- успех после фазы 5: кластер поднимается, база доступна, отказ явный, чужие данные не форматируются; skip `test_fileset_directory_is_not_yet_a_cluster_pdisk` больше не закрывает functional
- успех ручного каркаса: узлы стартуют, `ydb scheme ls` отвечает, в логе нет ошибки открытия каталога
- провал: open error без явной причины, зависание, форматирование неподготовленного каталога, skip после фазы 5

---

## Шаг 7. Санитайзеры шире уже прогнанного подмножества FileSet

**Цель.** Закрыть спецификацию B5: чистые sanitizer-сборки не только для 8 тестов `TPDiskFileSet`. После rebase локально прошли только FileSet ASan 8 и FileSet TSan 8. Полный `pdisk/ut`, `pdisk_io/ut`, `ut_blobstorage`, functional и MSan не запускались.

**Предусловия.** Отдельная сборка на каждый sanitizer. Для thread у functional blobstorage нужны `ram:32 cpu:4`, suite становится large. `pdisk/ut` под sanitizer — large, `SPLIT_FACTOR(20)`. `ut_blobstorage` без sanitizer уже требует `ram:32`.

**Команды.**

```bash
./ya make --build relwithdebinfo --sanitize=address -tA ydb/core/blobstorage/pdisk/ut -F '*TPDiskFileSet*'
./ya make --build relwithdebinfo --sanitize=thread  -tA ydb/core/blobstorage/pdisk/ut -F '*TPDiskFileSet*'

./ya make --build relwithdebinfo --sanitize=address -tA ydb/core/blobstorage/pdisk/ut
./ya make --build relwithdebinfo --sanitize=thread  -tA ydb/core/blobstorage/pdisk/ut
./ya make --build relwithdebinfo --sanitize=memory  -tA ydb/core/blobstorage/pdisk/ut
./ya make --build relwithdebinfo --sanitize=address -tA ydb/library/pdisk_io/ut
./ya make --build relwithdebinfo --sanitize=thread  -tA ydb/library/pdisk_io/ut
./ya make --build relwithdebinfo --sanitize=memory  -tA ydb/library/pdisk_io/ut

./ya make --build relwithdebinfo --sanitize=address -tA ydb/core/blobstorage/ut_blobstorage
./ya make --build relwithdebinfo --sanitize=thread  -tA ydb/core/blobstorage/ut_blobstorage
./ya make --build relwithdebinfo --sanitize=address -tA ydb/tests/functional/blobstorage -F 'test_fileset_pdisk.py'
./ya make --build relwithdebinfo --sanitize=thread  -tA ydb/tests/functional/blobstorage -F 'test_fileset_pdisk.py'

./ya make --build relwithdebinfo --sanitize=memory -tA ydb/core/blobstorage/pdisk/ut -F '*TPDiskFileSet*'
./ya make --build relwithdebinfo -tA ydb/core/blobstorage/pdisk/ut -F 'TPDiskFileSet*' --test-retries 50
```

**Ожидаемый результат.**

- успех: FileSet ASan/TSan снова 8 тестов `Ok`; полный `pdisk/ut` и `pdisk_io/ut` под sanitizer `Ok`; нет `ERROR: AddressSanitizer`, `WARNING: ThreadSanitizer`, `MemorySanitizer`; 50 повторов `TPDiskFileSet` зелёные
- провал: sanitizer-отчёт сильнее зелёного unittest. Под TSan functional FileSet сейчас снова покажет skip кластерного кейса: до фазы 5 это ожидаемо, sanitizer при этом должен быть чистым

---

## Шаг 8. Совместимость

**Цель.** Закрыть спецификацию B3 и P7.4: PDisk, отформатированный предыдущим релизом, открывается новым и наоборот; хуки в общем коде не ломают upgrade/downgrade.

**Предусловия.** Сеть до хранилища релизных бинарников. Тесты `ydb/tests/compatibility/common` — `SIZE(LARGE)`, `cpu:4`. Downloader кладёт `ydbd-init` / `ydbd-inter`. Версии по умолчанию задаёт `ydb/tests/library/compatibility/versions.inc`: `stable-26-3-1`, `stable-26-4-1`, `prestable-27-1-1`. Фикстуры поднимают `MIRROR_3_DC` на файловых PDisk. Отдельный FileSet-сценарий B3/B6 появится после фазы 5.

**Команды.**

```bash
./ya make --build relwithdebinfo -tA ydb/core/blobstorage/pdisk/ut -F '*PDiskCompatibilityInfo*'
./ya make --build relwithdebinfo -tA ydb/tests/compatibility
./ya make --build relwithdebinfo -tA ydb/tests/compatibility/common
./ya make --build relwithdebinfo -tA ydb/tests/compatibility/rolling
./ya make --build relwithdebinfo --sanitize=address -tA ydb/tests/compatibility
```

Версии можно переопределить:

```bash
./ya make --build relwithdebinfo -tA ydb/tests/compatibility \
  -DYDB_COMPAT_INIT_REF=stable-26-3-1 \
  -DYDB_COMPAT_INTER_REF=stable-26-4-1 \
  -DYDB_COMPAT_TARGET_REF=current
```

ASan compatibility входит в ночной workflow. TSan/MSan для скачанных бинарников в `binaries/ya.make` не поддержаны: sanitizer fallback берёт несанитайзерные бинарники.

Для FileSet после фазы 5, вручную:

1. Отформатировать каталог текущим `ydbd`.
2. Открыть блочный PDisk предыдущим релизом и наоборот.
3. Стартовать старый бинарник с каталогом FileSet в конфиге (B6).

**Ожидаемый результат.**

- успех: `PDiskCompatibilityInfo` проходит; compatibility-тесты завершаются `Ok`; данные читаются после upgrade и downgrade; старый бинарник с каталогом FileSet даёт ошибку открытия и не меняет файлы
- провал: ошибка скачивания бинарника, `FAIL`, потеря данных после смены версии, изменение файлов каталога FileSet старым бинарником. Сравните `find ... -printf` или контрольные суммы до и после

---

## Шаг 9. L7, L8 и L14

**Цель.** Измерить `O_SYNC` против `O_DSYNC`, стратегию подготовки чанка и устойчивость к потере питания. Без этих измерений v1 оставляет `O_SYNC` и `fallocate` без заливки нулями; Q12 и Q13 остаются открытыми.

**Предусловия.** Машины T7: реальные SATA и NVMe, по возможности с FUA и без, с возможностью отключить питание. Отдельный диск, не системный. Матрица L7–L11: ext4 и XFS; заполнение около 20 %, 90 %, 98 %; один PDisk и три PDisk. На 98 % уменьшите `filesystem_reserve` или используйте уже созданные чанки. На этом head FileSet всегда открывает файлы с `O_SYNC`. Полей `sync_mode` и `chunk_prepare` в конфиге нет.

**Команды подготовки.**

```bash
DEV=nvme0n1   # или sda; только выделенный диск
cat /sys/block/$DEV/queue/fua
cat /sys/block/$DEV/queue/rotational
lsblk -d -o NAME,ROTA,TYPE,SIZE,MODEL,TRAN

./ya make --build relwithdebinfo ydb/apps/ydbd ydb/apps/ydb ydb/tools/stress_tool
```

Поднимите кластер FileSet на выделенном диске, затем нагрузку.

L7/L8 сначала можно закрыть stand-alone программой P0.11 на тех же устройствах, без FileSet. Сравнение внутри FileSet потребует тестовой сборки или появления ручек. Значения по умолчанию не меняйте по результату loop или виртуального диска.

### Шаг 9.1. L7 — `O_SYNC` против `O_DSYNC` (Q12)

**Цель.** Сравнить задержку записи при `O_SYNC` и `O_DSYNC`.

**Предусловия.** Реальный SATA или NVMe. Записан FUA.

**Команды.** Писать 4 КиБ, 64 КиБ, 256 КиБ и 1 МиБ при глубине очереди 1, 4 и 16, в уже записанные файлы и в только что выделенные.

```bash
cat > /tmp/pdisk_write.pb.txt <<'EOF'
PDiskWriteLoad: {
    PDiskId: 1
    DurationSeconds: 120
    IntervalMsMin: 0
    IntervalMsMax: 0
    InFlightWrites: 16
    Sequential: false
    IsWardenlessTest: false
}
EOF
curl "http://127.0.0.1:8765/actors/load" \
  -H "Content-Type: application/x-protobuf-text" \
  --data mode=start --data all_nodes=false \
  --data config="$(cat /tmp/pdisk_write.pb.txt)"
```

`PDiskId` и `PDiskGuid` возьмите со страницы PDisk узла. Результаты: `http://<node>:8765/actors/load`, кнопка Results.

Для stand-alone сравнения открывайте файл с `O_DIRECT|O_SYNC` и отдельно с `O_DIRECT|O_DSYNC`, те же размеры и глубины, на выделенном разделе ext4 и XFS.

Пишите p50/p95/p99/p99.9, CPU на операцию, записи на устройство, flush и время ожидания резервирования.

**Ожидаемый результат.**

- успех измерения: есть таблица latency по устройствам, ФС, размерам и глубинам, записан FUA
- успех смены умолчания: `O_DSYNC` становится значением по умолчанию только если p99 на низкой нагрузке лучше хотя бы на одном типе устройства, ни на одном не хуже, и L14 для `O_DSYNC` прошёл
- провал: нет реального устройства; решение принято по loop; `O_DSYNC` сделали умолчанием без L14. Иначе оставить `O_SYNC`. Shred для `O_DSYNC` требует отдельного доказательства: оба прохода перезаписи должны оказаться на диске

### Шаг 9.2. L8 — `chunk_prepare` (Q13)

**Цель.** Сравнить три режима подготовки нового чанка.

**Предусловия.** Те же устройства, что для L7. Кластер FileSet или stand-alone программа.

**Команды.** Три режима: только `fallocate`; заливка нулями до READY; заливка READY в простое. Повторить L3 на каждом режиме.

```bash
./ydb/apps/ydb/ydb -e grpc://<node>:2135 -d /Root/db workload kv init --rows 1000
./ydb/apps/ydb/ydb -e grpc://<node>:2135 -d /Root/db workload kv run upsert --threads 1 --seconds 3600
```

Пока ручки нет, stand-alone программа пишет первый блок в файл после одного `fallocate` и после `fallocate` плюс нули.

**Ожидаемый результат.**

- успех измерения: записаны задержка первой записи в новый чанк и лишние байты на ГиБ пользовательских данных
- успех смены умолчания: выигрыш окупает дополнительные записи на маленьком SSD
- провал: умолчание изменено без измерения. Иначе оставить `fallocate`

### Шаг 9.3. L14 — отключение питания

**Цель.** Доказать, что подтверждённая запись не теряется при потере питания. Для `O_SYNC` тест обязателен для v1.

**Предусловия.** Можно резать питание выделенной машины или выполнить DR3: `dm-log-writes` либо сброс VM на реальных ext4 и XFS. Для VM нужен KVM.

**Команды.** Под нагрузкой, в том числе сразу после создания чанков. Пример DR3 через сброс VM:

```bash
# гостевая ФС на отдельном диске, кластер FileSet под нагрузкой kv
# затем virsh destroy <vm>  либо echo b > /proc/sysrq-trigger внутри гостя
# после старта:
./ydb/apps/ydbd/ydbd tools disk info --main-key 1 /var/lib/ydb/pdisk1
./ydb/apps/ydb/ydb -e grpc://<node>:2135 -d /Root/db workload kv run select --threads 1 --seconds 60
```

`dm-log-writes` требует root, модуль `dm-log-writes` и отдельное устройство журнала. Журнал после сбоя проигрывается на копии, затем проверяется целостность подтверждённых записей.

**Ожидаемый результат.**

- успех: нет потерянной подтверждённой записи, нет повреждённого закоммиченного чанка; после рестарта PDisk стартует, последние подтверждённые данные на месте
- провал: потеря acknowledged write, битый чанк, PDisk не стартует
- если устройств T7 нет: зафиксировать это в отчёте. L7 и L8 остаются открытыми, умолчания не меняются. Для `O_SYNC` отсутствие T7 закрывается DR3 на реальных ext4 и XFS, не loop без FUA

Смежные измерения фазы 7 на той же матрице: L1–L6, L9–L13. Без них лимиты smoke-тестов остаются стартовыми.

---

## Шаг 10. Эксперимент 8 ГиБ `mirror-3-dc`

**Цель.** Проверить осуществимость маленькой установки до заморозки формата. Это цель из приложения F, не измеренная ёмкость.

**Предусловия.**

- три узла, схема `mirror-3-dc`, один realm на узел
- на каждом узле своя ФС 8 ГиБ, общая для трёх PDisk
- каждый PDisk с логической ёмкостью 10 ГиБ
- на каждом PDisk один static VDisk и один database VDisk
- служебные файлы и резервы входят в 8 ГиБ
- резервы не уменьшать, диски не добавлять
- сеть между узлами, собранный `ydbd` с FileSet
- harness каталогов желателен; без него кластер поднимается вручную

Оценка модели: при чанках 32 МиБ нужно около 8.56 ГиБ на узел до накладных расходов ФС. Если профиль не влезает, зафиксировать ограничивающий ресурс и повторить с чанком 16 МиБ (Q2) под тем же лимитом 8 ГиБ.

**Команды.** Пример loop только на выделенной машине, повторить на каждом узле:

```bash
truncate -s 8G /var/tmp/fileset-node1.img
sudo losetup -fP /var/tmp/fileset-node1.img
LOOP=$(losetup -j /var/tmp/fileset-node1.img | cut -d: -f1)
sudo mkfs.ext4 -m 0 -F "$LOOP"
sudo mkdir -p /mnt/fileset-n1
sudo mount "$LOOP" /mnt/fileset-n1
for i in 1 2 3; do
  sudo mkdir -p /mnt/fileset-n1/pdisk$i
  sudo chown "$(whoami)" /mnt/fileset-n1/pdisk$i
  ./ydb/apps/ydbd/ydbd tools disk obliterate /mnt/fileset-n1/pdisk$i
done
df -B1 /mnt/fileset-n1
```

На ext4 для тома только с данными используйте `-m 0`, иначе 5 % reserved blocks съедят бюджет. Повторить XFS на тех же 8 ГиБ.

Порядок:

1. Сначала тот же опыт на текущем файловом бэкенде: измерить след VDisk и спрос лога. Для маленького SSD выставить `MaxCommonLogChunksSSD = 14` и `CommonStaticLogChunks = 3`, проверить фактическое разбиение. Записать `EnableTinyDisks`, heap mode, цветовые пороги и compaction.
2. Повторить на FileSet с общим учётом места.
3. Загрузить 1 ГиБ живых пользовательских данных на кластер, до репликации.
4. Перезаписывать ключи с постоянным живым объёмом: отдельно 1 обновление/с и 10 обновлений/с.
5. Дождаться минимум трёх обрезок лога и compaction.
6. Перезапустить один узел под нагрузкой, дать ему догнать остальных.
7. Сверить последние подтверждённые значения с эталоном нагрузки.

```bash
./ydb/apps/ydb/ydb -e grpc://<node>:2135 -d /Root/db workload kv init --rows <N>
./ydb/apps/ydb/ydb -e grpc://<node>:2135 -d /Root/db workload kv run upsert --threads 1
```

`--rows` и размер строки подобрать так, чтобы живых данных было 1 ГиБ до репликации.

Смотреть место и цвет по каждому узлу и PDisk, не среднее по кластеру. Снимать `st_blocks * 512`, не `st_size`:

```bash
df -B1 /mnt/fileset-n1
stat -c '%n %s %b' /mnt/fileset-n1/pdisk1/data/* | head
```

Дополнительно записывать: пик и установившееся занятое место, минимум свободных блоков, худший цвет, занятые/READY/удаляемые чанки, самый большой запрос compaction, high-water mark лога, задержку обрезки, время возврата блоков, p99 commit, байты устройства на логический байт.

**Ожидаемый результат.**

- успех: кластер поднимается и достигает цели на всех трёх ФС; запись идёт без отказов по месту и без терминальных ошибок диска; compaction и обрезка лога продолжаются; избыточность восстанавливается без ручной очистки
- провал или незакрытая цель: цель не достигнута. Это результат эксперимента: записать ограничивающий ресурс, формат не фиксировать. Успех на файловом бэкенде не заменяет повтор на FileSet. Короткий рестарт не доказывает ёмкость при долгом отказе узла

---

## Шаг 11. Матрица XFS

**Цель.** Повторить FileSet-проверки на XFS. Локальные тесты шли на ext4. Спецификация D9: v1 только ext4 и XFS. Exit criteria v1: все тесты v1 проходят на ext4 и XFS.

**Предусловия.** Пакет `xfsprogs`, root для loop или отдельный раздел. Каталог должен поддерживать `O_DIRECT`. Не использовать ramfs. Для project quota монтировать с `prjquota`. Для reflink нужен XFS с reflink.

**Команды.**

```bash
sudo apt-get install -y xfsprogs
truncate -s 20G /var/tmp/fileset-xfs.img
sudo losetup -fP /var/tmp/fileset-xfs.img
LOOP=$(losetup -j /var/tmp/fileset-xfs.img | cut -d: -f1)
sudo mkfs.xfs -f "$LOOP"
sudo mkdir -p /mnt/fileset-xfs
sudo mount -o prjquota "$LOOP" /mnt/fileset-xfs
sudo mkdir -p /mnt/fileset-xfs/pdisk1 /mnt/fileset-xfs/pdisk2
sudo chown "$(whoami)" /mnt/fileset-xfs/pdisk1 /mnt/fileset-xfs/pdisk2
findmnt -no FSTYPE,OPTIONS /mnt/fileset-xfs

export TMPDIR=/mnt/fileset-xfs/tmp
mkdir -p "$TMPDIR"
./ya make --build relwithdebinfo -tA ydb/core/blobstorage/pdisk/ut -F '*TPDiskFileSet*'
./ya make --build relwithdebinfo -tA ydb/library/pdisk_io/ut
./ya make --build relwithdebinfo -tA ydb/core/blobstorage/pdisk/ut
./ya make --build relwithdebinfo -tA ydb/tests/functional/blobstorage -F 'test_fileset_pdisk.py'
```

Дополнительно на XFS:

- **M7.** Project quota на каталог одного из двух PDisk.
- **X9 / DR6.** Reflink-копия каталога при работающем PDisk: `cp -a --reflink=always`.
- **S1–S4.** Заполнение ФС снаружи, пока логический диск почти пуст.
- **S7.** Исчерпание inode при свободных байтах.
- Отложенное освобождение: место считать свободным только после `statvfs`.

```bash
sudo xfs_quota -x -c 'project -s -p /mnt/fileset-xfs/pdisk1 11' /mnt/fileset-xfs
sudo xfs_quota -x -c 'limit -p bhard=2g 11' /mnt/fileset-xfs
sudo xfs_quota -x -c 'report -p' /mnt/fileset-xfs
```

Для остановленного PDisk копировать `cp -a --reflink=never --sparse=never` или `tar`. Обычный `cp -a` на XFS разделяет блоки и с оригиналом: так копировать работающий PDisk нельзя.

Если loop запрещён, использовать отдельный раздел. Повторить на XFS также DR3, если есть возможность сброса питания или VM.

**Ожидаемый результат.**

- успех: `TPDiskFileSet` снова 8 тестов `Ok`; `pdisk_io/ut` и `pdisk/ut` `Ok`; functional сейчас снова 2 passed и 1 skipped; квота ограничивает только свой PDisk, `SpaceLimitedBy` = directory quota; после reflink проверка видит потерянные резервы, рестарт их чинит при достаточном месте; освобождённое место учитывается только после `statvfs`
- провал: успех только на ext4 матрицу XFS не закрывает; `obliterate` на не-XFS/не-ext4 должен отказаться — если он проходит, это провал `CheckFilesystem`

Настоящий FileSet functional на XFS — после фазы 5. Текущий functional на XFS проверяет harness на файловых PDisk.

---

## Шаг 12. Остальные пункты плана спецификации

**Цель.** Закрыть пункты Part 3, которые не покрыты восемью тестами `TPDiskFileSet` и не входили в локальный прогон после rebase.

**Предусловия.** Шаги 3 и 6.1 зелёные. Для кластерных пунктов нужны каталоги в harness или ручной кластер из шага 6.2.

### Шаг 12.1. Интеграция PDisk/VDisk на FileSet

**Цель.** Прогнать регрессию файлового PDisk и зафиксировать, что I4, I6, I9 на FileSet ещё открыты.

**Предусловия.** Шаг 3 зелёный.

**Команды.**

```bash
./ya make --build relwithdebinfo -tA ydb/core/blobstorage/vdisk/synclog/ut_real_pdisk
./ya make --build relwithdebinfo -tA ydb/core/blobstorage/ut_vdisk
./ya make --build relwithdebinfo -tA ydb/core/blobstorage/ut_vdisk_io
```

**Ожидаемый результат.**

- успех сейчас: `Ok` на файловом PDisk
- провал: `FAIL`/`CRASHED`
- незакрыто: те же сценарии на FileSet, пока suite не умеют `UseFileSet`

### Шаг 12.2. Shred на FileSet (I8)

**Цель.** Прогнать ShredPDisk на бэкенде по умолчанию и зафиксировать, что FileSet I8 ещё открыт.

**Предусловия.** Сборка с `-DYDB_ENABLE_PDISK_SHRED=yes`.

**Команды.**

```bash
./ya make --build relwithdebinfo -DYDB_ENABLE_PDISK_SHRED=yes -tA ydb/core/blobstorage/pdisk/ut -F 'ShredPDisk*'
```

**Ожидаемый результат.**

- успех сейчас: 13 тестов `Ok` на пути по умолчанию
- провал: любое падение ShredPDisk
- незакрыто: тот же suite на FileSet, пока ShredPDisk не умеет каталог. Спецификация требует полный READY, грязные log-чанки, crash до WIPING, во время каждого прохода и вокруг удаления

### Шаг 12.3. Исчерпание места, несколько PDisk, квоты, стабильность

**Цель.** Закрыть S1–S4, M4, M6, QT1–QT6, N1/N2, DR4 после фаз 4–7 и harness.

**Предусловия.** FileSet-кластер. Для S1 functional — 10 раз подряд; unit-версия — 100 раз подряд.

**Команды.** Пока harness не готов, S1 можно воспроизвести вручную: кластер FileSet, `fallocate` большого файла рядом с каталогами PDisk, запись в базу, затем удаление этого файла.

```bash
fallocate -l 2G /var/lib/ydb/fill-space.bin
./ydb/apps/ydb/ydb -e grpc://127.0.0.1:2135 -d /Root/db workload kv run upsert --threads 1 --seconds 60
rm -f /var/lib/ydb/fill-space.bin
```

Остальные пункты:

- M4: 3 узла `mirror-3-dc`, 3 PDisk на ФС, потеря одной ФС — база доступна
- M6: два процесса `ydbd` на одной ФС
- QT1–QT6: квоты, в том числе R = 6 при долгом отказе узла
- N1/N2: длинный прогон с nemesis, в том числе заполнение ФС
- DR4: рестарт с тысячами chunk-файлов, сравнение времени старта с файловым PDisk (Q15)

**Ожидаемый результат.**

- успех S1: процесс не падает, PDisk/VDisk не уходят в error, self-heal не стартует, чтения живы; после освобождения места запись возобновляется
- провал: crash, error state, self-heal, запись не возобновляется после освобождения места

### Шаг 12.4. Совместимость инструментов и копирование

**Цель.** Проверить F7/F8, B4 и честность текущего functional skip.

**Предусловия.** Остановленный каталог FileSet для копирования. Два прогона нагрузки PDisk для B4: на `origin/main` и на head ветки реализации.

**Команды.**

```bash
./ydb/apps/ydbd/ydbd tools disk info --main-key 1 /var/lib/ydb/pdisk1
./ydb/apps/ydbd/ydbd tools disk metadata read --main-key 1 --json /var/lib/ydb/pdisk1
# B4: PDiskWriteLoad / PDiskLogLoad до и после изменения, см. шаг 9.1
python3 - <<'PY'
import os, tempfile
from ydb.tests.library.harness.kikimr_config import KikimrConfigGenerator
paths = [info['pdisk_path'] for info in KikimrConfigGenerator().pdisks_info]
assert paths and all(not os.path.isdir(p) for p in paths)
print('harness still uses file-backed PDisks')
PY
```

**Ожидаемый результат.**

- успех: CLI читает остановленный каталог; B4 не показывает значимой разницы на блочном/файловом пути; скрипт подтверждает, что harness всё ещё использует файловые пути, поэтому текущий skip честный
- провал: CLI портит каталог; B4 показывает регрессию; harness уже создаёт каталоги, а functional всё ещё skip

---

## Шаг 13. Итоговые критерии приёмки

**Цель.** Решить, закрыты ли пропуски локального прогона на отдельной машине.

**Предусловия.** Шаги 1–12 выполнены или явно записаны как недоступные из-за отсутствия железа, root, KVM или harness.

**Команды.**

```bash
git rev-parse HEAD
git rev-parse origin/cursor/fileset-pdisk-impl-c6f0
# эти два SHA должны совпасть
grep -n 'EnableFileSetPDisk' ydb/core/protos/feature_flags.proto
# ожидается тег 450
./ydb/apps/ydbd/ydbd tools disk --help
# ожидаются obliterate, format, info
```

Затем сверьте журнал прогона со списком ниже.

**Ожидаемый результат.** Прогон закрывает пропуски, если выполнено всё ниже.

1. Шаг 3 зелёный: 91 / 440 / 8 / ASan 8 / TSan 8 / nodewarden 636 / functional 2 passed и 1 skipped.
2. Шаг 4: flake `WilsonTrace.LogWriteChunkWriteChunkRead` либо не повторяется на 20 изолированных запусках и полном `pdisk/ut`, либо заведён как отдельный дефект.
3. Шаг 5: `ydb/` small+medium `relwithdebinfo`; sanitizer ASan/TSan/MSan на задетых целях и, если машина тянет, на всём `ydb/`; large, включая `ut_pdiskfit` и `functional/config`; регрессия B1/B2 из шага 5.6 зелёная.
4. Шаг 7: sanitizer-сборки без отчётов, включая полный `pdisk/ut` и MSan.
5. Шаг 8: compatibility зелёная; `PDiskCompatibilityInfo` проходит; после фазы 5 старый бинарник не портит каталог FileSet.
6. Шаг 6: functional FileSet больше не skip и проходит F1–F9. До фазы 5 текущий skip допустим только у `test_fileset_directory_is_not_yet_a_cluster_pdisk`.
7. Шаг 11: XFS повторяет ext4, включая M7, X9/DR6 и S1–S4, когда для них есть harness или ручной кластер.
8. Шаг 9: L7/L8/L14 либо измерены на реальных SATA/NVMe, либо явно оставлены на умолчаниях `O_SYNC` и `fallocate`. Для `O_SYNC` без резки питания выполнен DR3 на ext4 и XFS.
9. Шаг 10: эксперимент 8 ГиБ либо прошёл, либо зафиксировал ограничивающий ресурс. До этого формат не фиксировать.

Критерии выхода v1 из спецификации, которые этот runbook не заменяет: нет открытого дефекта с потерей данных, crash или блокировкой recovery; блочная регрессия без функциональных изменений кроме 15.2; Q12–Q15 либо отвечены измерением, либо оставлены на безопасном умолчании.

**Признаки провала приёмки.** Любой шаг 3–8 красный; skip после фазы 5; матрица только на ext4; смена `O_SYNC`/`fallocate` без измерения; заморозка формата до эксперимента 8 ГиБ.

Записывайте для каждого шага: коммит, ФС, ядро, устройство, FUA, команду, код выхода и вердикт. Без этой записи повтор на другой машине нельзя сравнить с текущим прогоном.
