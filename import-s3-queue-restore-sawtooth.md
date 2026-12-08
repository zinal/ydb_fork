# ImportS3: пилообразный `queue_restore` после обновления YDB

Заметка для разбора логов в новом диалоге. Код сверен по деревьям тегов, а не по заявлению, на какой ступени «сломалось». Номера строк — commit [`7efca2d27a099318b58883da522cb227bbf46382`](https://github.com/ydb-platform/ydb/commit/7efca2d27a099318b58883da522cb227bbf46382) (`main` на момент разбора). На тегах 25.3–26.2 строки другие, имена символов те же.

Задание, которое выполнялось: **обычный ImportS3**. Не incremental restore и не restore из backup collection.

## Входные данные

Пользователь обновлялся по лестнице. Графики «до» и «после» он сам отнёс к переходу 25.3.1.ent.3 → 25.4.1.ent.3. Эту привязку не считать доказанной: смотреть все ступени.

| Тег | Commit (peeled) |
|---|---|
| 25.3.1.ent.3 | `454b74b9186e1bb0fec80c65741aa72b52e54dc1` |
| 25.4.1.ent.3 | `2149851364cfdfedade056a3cfbcb40f3329050a` |
| 26.1.1.ent.4 | `c001cd41d9969cbc184bc511f2ac07ee205b4f25` |
| 26.2.1.ent.9 | `232a8900ac6e96800ee6aac224ce6ef019be707f` |
| 26.3.1.ent.6 | `519a64390b7ed313a1b7851a064394ca6a0bf052` |

Одна и та же резервная копия, те же параметры кластера, то же железо. Восстановление оба раза заняло около двух часов и дописало около 9 ТБ.

Префиксы графиков: `before_` — гладкое восстановление, `after_` — пила.

### До (гладко)

- `queue_restore` / `EnqueuedTasks`: с ~25 000 плавно в 0 за ~2 ч (на графике примерно 15:25–17:20).
- `InFlyTasks`: полка ровно на 200 всё время активной заливки.
- `DbDataBytes`: монотонный рост 0 → ~9 ТБ.
- CPU dynnodes: ровные 60–90 % без игл.
- IC: ровные ~2.5–3.5 ядра на узел, пока идёт заливка.

### После (пила)

- `EnqueuedTasks`: с ~25 000 многократно падает почти в 0 и тут же возвращается на чуть меньший пик. Сначала зубья реже (порядка нескольких минут), к концу очереди чаще. Огибающая снижается, очередь доезжает до нуля примерно за те же 2 ч (на графике примерно 10:20–12:10).
- `InFlyTasks`: в те же моменты 200 → 0 → снова 200. Полка 200 не изменилась.
- CPU dynnodes: на ранних крупных зубьях (примерно 10:40–11:05) иглы user+batch до 800–1100 %. Дальше шкала раздута этими иглами, мелкие зубья на ней не видны. Между иглами загрузка выглядит низкой.
- IC в течение всей заливки остаётся высоким и сравнительно ровным.
- `DbDataBytes` во время пилы растёт гладко. Два отдельных провала на несколько ТБ — уже после опустошения очереди (примерно 12:10 и 12:35), с возвратом на ~9 ТБ за минуты. CPU dynnodes в эти моменты низкий.

## Повторный запрос тех же метрик провалов не содержит

Живой тёмный дашборд во время ImportS3 показывал пилу `queue_restore` (`EnqueuedTasks` и `InFlyTasks` падали в 0 и возвращались). Через несколько часов Explore по Prometheus `Prometheus-RC0-1002` за тот же интервал:

```promql
sum(tablets_InFlyTasks{queue="queue_restore", database="/GPB/RC0_REPLICA"})
```

даёт гладкую полку около 190: подъём примерно за минуту, ровное плато, спад в 0 за минуту. Точек на нуле внутри плато нет. Это уже не «линия обошла дырку», а сохранённые сэмплы.

Отсюда: нули InFly, которые были на дашборде, в TSDB не записывались. Реальный `Cleanup`/`TEvCancelRestore`/долгий простой брокера оставил бы дырку и в позднем range query. Короткий `TScheduler::Configure` (нули только под lock, доли секунды) скрейп почти никогда не ловит, так что и он эту пилу не рисует.

Оба скриншота сняты в московском времени, это не сдвиг пояса. Подписи осей на картинках читаются по-разному (Explore 13:07–13:29, на дашборде видны деления около 15:00), но выбранные интервалы пересекаются. На пересечении поздний `sum(InFlyTasks)` гладкий, значит провалы InFly с живого дашборда в TSDB не лежат.

Пока так же не перепроверен `sum(tablets_EnqueuedTasks{queue="queue_restore", database="/GPB/RC0_REPLICA"})`. Если и он гладкий, пила очереди целиком приборная. Если провалы остались только у него, смотреть уже его, не InFly.

Живой ноль при гладком TSDB даёт не брокер, а вычисление/отрисовка:

- Панель дашборда — не тот запрос, что Explore. Типично `... or vector(0)`, subquery с коротким окном, `min()`/`min_over_time`, recording rule, другой `database` или отсутствие фильтра `database`. Правило, посчитанное в момент, когда скрейп ещё не успел, записывает 0 в свой ряд; сырой `sum()` этого 0 не содержит.
- У панели включено Null as zero, а запрос на части шагов вернул пустой vector (таймаут Prometheus под нагрузкой, слишком мелкий step, серия помечена stale). Explore по умолчанию так не подменяет пустоту нулём и попадает шагами в реальные сэмплы.
- Дашборд смотрел другой источник (реплика с отставанием, remote-write до дозаписи), а Explore — уже полный `Prometheus-RC0-1002`.

Скрейп, который не удался, дырку бы сохранил: поздний запрос тоже показал бы провал. Раз точки на полке есть и все около 190, скрейпы InFly прошли.

Иглы CPU на том же тёмном дашборде этим не отменяются. Их нужно заново снять тем же способом, что и InFly. Если иглы в Prometheus остаются, а очередь гладкая, нагрузка была настоящей, а пила очереди — нет.

## Что из графиков уже следует

`EnqueuedTasks` и `InFlyTasks` — gauge-счётчики resource broker, подгруппа `queue=queue_restore`. Это не производная и не «скорость завершения».

- Задача `restore` просит 1 CPU и 0 памяти. Лимит очереди по умолчанию — 10 CPU на узел. Полка InFly = 200 означает примерно 20 узлов, у каждого брокер забит. Падение **суммы** почти в 0 означает, что опустели все эти брокеры в один момент, а не один узел.
- Огибающая снижается, длительность та же. Прогресс настоящий, работа не начинается с нуля каждые несколько минут. Повторная закачка 9 ТБ с начала на каждом зубе несовместима с теми же двумя часами.
- Гладкие `DbDataBytes` и IC во время пилы: байты продолжают оседать. Пауза короче разрешения двухчасового графика либо счётчик очереди мигает, а акторы не останавливаются.
- Поздние провалы `DbDataBytes` — другой эффект. Переписать несколько ТБ за минуту нельзя. Это пропадание отчёта таблеток (рестарт, дырка скрейпа), а не вторая заливка. Очередь к этому времени уже пустая.

`DbDataBytes` — простой счётчик executor-а таблетки, не объём VDisk:

- [`ydb/core/tablet_flat/flat_executor_counters.h`](https://github.com/ydb-platform/ydb/blob/7efca2d27a099318b58883da522cb227bbf46382/ydb/core/tablet_flat/flat_executor_counters.h#L31) — `DB_DATA_BYTES` / `"DbDataBytes"`.

## Как ImportS3 попадает в `queue_restore`

1. SchemeShard для item в состоянии `Transferring` шлёт scheme-операцию restore:
   [`TransferData`](https://github.com/ydb-platform/ydb/blob/7efca2d27a099318b58883da522cb227bbf46382/ydb/core/tx/schemeshard/schemeshard_import__create.cpp#L1129-L1142), лог `TImport::TTxProgress: Restore propose`.
2. DataShard в `TRestoreUnit::Run` поднимает загрузчик на **batch pool** (поэтому иглы CPU batch совпадают с массовым пересозданием акторов):
   [`restore_unit.cpp`](https://github.com/ydb-platform/ydb/blob/7efca2d27a099318b58883da522cb227bbf46382/ydb/core/tx/datashard/restore_unit.cpp#L41-L53).
3. Загрузчик ставит одну задачу на шард и ждёт слот:
   [`AllocateResource`](https://github.com/ydb-platform/ydb/blob/7efca2d27a099318b58883da522cb227bbf46382/ydb/core/tx/datashard/import_s3.cpp#L321-L336).
   Имя задачи по умолчанию `"restore"`, приоритет 10: [`datashard_config.proto`](https://github.com/ydb-platform/ydb/blob/7efca2d27a099318b58883da522cb227bbf46382/ydb/core/protos/datashard_config.proto#L13-L14).
4. Очередь и тип задачи в дефолтном конфиге брокера, CPU лимит 10, default duration 5 минут:
   [`resource_broker.cpp`](https://github.com/ydb-platform/ydb/blob/7efca2d27a099318b58883da522cb227bbf46382/ydb/core/tablet/resource_broker.cpp#L1574-L1582) и [`#L1717-L1720`](https://github.com/ydb-platform/ydb/blob/7efca2d27a099318b58883da522cb227bbf46382/ydb/core/tablet/resource_broker.cpp#L1717-L1720).
5. Постановка увеличивает `EnqueuedTasks`, старт — уменьшает его и увеличивает `InFlyTasks`:
   [`InsertTask` / `EraseTask`](https://github.com/ydb-platform/ydb/blob/7efca2d27a099318b58883da522cb227bbf46382/ydb/core/tablet/resource_broker.cpp#L187-L255).

Смерть загрузчика снимает его задачи с брокера:

- Poison → `NotifyDied` → `TEvNotifyActorDied`: [`import_s3.cpp`](https://github.com/ydb-platform/ydb/blob/7efca2d27a099318b58883da522cb227bbf46382/ydb/core/tx/datashard/import_s3.cpp#L1221-L1225) и обработчики Poison на строках 1295, 1314, 1328.
- Брокер: [`NotifyActorDied` → `RemoveTasks`](https://github.com/ydb-platform/ydb/blob/7efca2d27a099318b58883da522cb227bbf46382/ydb/core/tablet/resource_broker.cpp#L616-L638) и [`#L1261-L1270`](https://github.com/ydb-platform/ydb/blob/7efca2d27a099318b58883da522cb227bbf46382/ydb/core/tablet/resource_broker.cpp#L1261-L1270).

`Restart()` внутри загрузчика (ретрай S3) **не** снимает задачу с брокера. Он только заново открывает объект. Лог: `[Import] Restarting import`. Это не обнуляет 25 000 ждущих задач.

## Что менялось по ступенькам

Горячий путь ImportS3 между 25.3.1.ent.3 и 25.4.1.ent.3 почти не менялся. Пилу нельзя вывести из diff-а одного только `import_s3.cpp` на этом переходе. Версию бинаря на графике «после» нужно подтвердить строкой старта процесса.

| Ступень | Существенное для этой пилы |
|---|---|
| 25.3 → 25.4 | `import_s3.cpp`: только текст S3-ошибки. В [`retry_policy.cpp`](https://github.com/ydb-platform/ydb/blob/7efca2d27a099318b58883da522cb227bbf46382/ydb/core/wrappers/retry_policy.cpp#L11-L33) ретраятся ещё HTTP 502 и `REQUEST_NOT_MADE`. В брокер добавлена отдельная очередь `queue_system_tablet_backup` (не `queue_restore`). Локальный бэкап системных таблеток переписан: снапшот + changelog, [`StartNewBackup`](https://github.com/ydb-platform/ydb/blob/7efca2d27a099318b58883da522cb227bbf46382/ydb/core/tablet_flat/flat_executor.cpp#L5836-L5896). |
| → 26.1 | Загрузчик обобщён на S3 и FS. Поведение постановки в брокер то же. В SchemeShard появляется обвязка backup collection; на обычный ImportS3 она не вызывается. |
| → 26.2 | Новый `incremental_restore_src_actor` тоже пишет в `queue_restore`. **Для обычного ImportS3 этот путь не используется.** |
| → 26.3 | Direct part import, флаг `EnableDataShardDirectPartImport`, **default false**. Включается только вместе с пустой таблицей: [`restore_unit.cpp`](https://github.com/ydb-platform/ydb/blob/7efca2d27a099318b58883da522cb227bbf46382/ydb/core/tx/datashard/restore_unit.cpp#L48-L53) и [`import_s3.cpp`](https://github.com/ydb-platform/ydb/blob/7efca2d27a099318b58883da522cb227bbf46382/ydb/core/tx/datashard/import_s3.cpp#L1274). Брокер индексирует задачи по клиенту и по смерти актора снимает все его задачи. Memory controller по-прежнему шлёт `TEvConfigure` только если вычисленный лимит изменился. |

## Отсеяно

- **Incremental restore и backup collection.** Другие операции. Для ImportS3 их логов быть не должно. Если в логе есть `TIncrementalRestoreSrcActor`, это не тот прогон.
- **Ретраи S3 сами по себе.** С 25.4 их больше (502, `REQUEST_NOT_MADE`), но они крутят уже выделенную задачу. `EnqueuedTasks` на 25 000 от этого в ноль не падает. Сотни строк `[Import] Restarting import` / `S3 error` в минуту зуба — сопутствующий шум, не причина пилы.
- **Штатная отмена ImportS3.** [`Cancel`](https://github.com/ydb-platform/ydb/blob/7efca2d27a099318b58883da522cb227bbf46382/ydb/core/tx/schemeshard/schemeshard_import__create.cpp#L1363-L1412) переводит операцию в `Cancelled` и для каждого item в `Transferring` зовёт [`CancelTransferring`](https://github.com/ydb-platform/ydb/blob/7efca2d27a099318b58883da522cb227bbf46382/ydb/core/tx/schemeshard/schemeshard_import__create.cpp#L1145-L1165) (лог `cancel restore's tx`). Обратно в заливку эта операция сама не возвращается. Очередь осталась бы пустой, а на графике она возвращается почти на ту же высоту и дописывает данные. Одна строка `cancel restore's tx` без немедленного нового `Restore propose` и без продолжения той же операции пилу не объясняет.
- **Полный перезапуск закачки с нуля на каждом зубе.** Не сходится с той же длительностью и гладким ростом `DbDataBytes`.
- **Локальный бэкап системных таблеток как прямой источник пилы.** Он занимает `queue_system_tablet_backup`, не `queue_restore`. Влияет, только если из-за него рестартует SchemeShard или Hive (тогда сработает вариант B). В 25.4 бэкапятся только корневые системные таблетки, не даташарды: [`NeedBackup`](https://github.com/ydb-platform/ydb/blob/7efca2d27a099318b58883da522cb227bbf46382/ydb/core/tablet_flat/tablet_flat_executor.cpp#L97-L123). Если в конфиге нет `SystemTabletBackupConfig`, в логе будет `Backup not configured` — вариант закрыт.
- **Direct part import как объяснение пилы очереди.** Не включается у «обычного» ImportS3, пока флаг выключен (default). К поздним провалам `DbDataBytes` возвращаться только если в логе есть direct write / abort резервации.

## Оставшиеся варианты

Проверять на **одной минуте**, где `EnqueuedTasks` касается нуля. Удобна ранняя, совпадающая с иглой CPU.

### A. `TEvConfigure` resource broker на всех узлах сразу

[`TScheduler::Configure`](https://github.com/ydb-platform/ydb/blob/7efca2d27a099318b58883da522cb227bbf46382/ydb/core/tablet/resource_broker.cpp#L845-L889) сначала снимает все задачи со всех очередей (счётчики проходят через 0), затем создаёт очереди заново и вставляет **те же** задачи обратно. Клиенты заново ничего не шлют, загрузчики не умирают, запись не обязана останавливаться. Это стыкуется с гладкими IC и `DbDataBytes`.

Кто шлёт конфиг: memory controller, и только если снимок лимита отличается от предыдущего.

- [`ApplyResourceBrokerConfig`](https://github.com/ydb-platform/ydb/blob/7efca2d27a099318b58883da522cb227bbf46382/ydb/core/memory_controller/memory_controller.cpp#L750-L772) — при равенстве конфига выходит сразу, иначе `TEvConfigure` с `Merge = true`.
- Обработчик брокера логирует `TEvConfigure: applying config merge` и `TEvConfigure: applying new config`: [`resource_broker.cpp`](https://github.com/ydb-platform/ydb/blob/7efca2d27a099318b58883da522cb227bbf46382/ydb/core/tablet/resource_broker.cpp#L1358-L1411).

Слабое место варианта: переконфигурация не создаёт десятки тысяч акторов, а иглы batch CPU на ранних зубьях похожи именно на массовое создание загрузчиков (они сидят на batch pool). Если игла CPU в ту же секунду — этот вариант хуже варианта B. Если игла только на первых зубьях и это компакция, вариант жив.

Окно нуля короткое (держит lock на время пересборки). На графике оно видно, только если скрейп попал в это окно. Регулярные глубокие нули требуют, чтобы конфиг реально менялся каждый такой интервал, а не один раз на старте.

**В логах на всех dynnode в одну и ту же секунду:**

- `TEvConfigure: applying config merge` или `Apply ResourceBroker`
- у memory controller меняется `activitiesLimitBytes` или лимит очереди

**И одновременно нет:**

- пачки `[Import] Submitting resource broker task`
- `OnTabletDead` на большинстве шардов
- `cancel restore's tx` / нового `Restore propose`

Один узел с `TEvConfigure` сумму по кластеру в ноль не обнуляет.

### B. Пачка даташардов умирает и поднимает тот же restore-tx

[`TDataShard::Cleanup`](https://github.com/ydb-platform/ydb/blob/7efca2d27a099318b58883da522cb227bbf46382/ydb/core/tx/datashard/datashard.cpp#L286-L299) при остановке, если пайплайн в restore и операция ждёт async job, вызывает [`KillAsyncJobActor`](https://github.com/ydb-platform/ydb/blob/7efca2d27a099318b58883da522cb227bbf46382/ydb/core/tx/datashard/datashard_active_transaction.cpp#L866-L872): Poison загрузчику → задача снята с брокера. После boot та же scheme-транзакция снова входит в `TRestoreUnit::Run` и ставит новую задачу. Позиция скачивания лежит в этой транзакции, поэтому байты не откатываются и общее время не удваивается.

Так получается и ноль очереди, и возврат InFly на 200, и игла batch CPU (новые акторы на batch pool), и гладкий рост байтов, если рестарт короче шага графика `DbDataBytes`.

Согласованность по всем ~20 узлам должна иметь общую причину: Hive (reassign, overload), OOM/kill узлов, рестарт SchemeShard/Hive, который роняет или переезжает шарды. Независимые рестарты отдельных таблеток дали бы ступеньку, а не ноль.

**В логах в ту же секунду, на большей части шардов, а не на единицах:**

- `OnTabletDead` ([`datashard.cpp`](https://github.com/ydb-platform/ydb/blob/7efca2d27a099318b58883da522cb227bbf46382/ydb/core/tx/datashard/datashard.cpp#L278-L283))
- следом boot и снова `Starting a operation` с `kind: Restore` ([`backup_restore_common.h`](https://github.com/ydb-platform/ydb/blob/7efca2d27a099318b58883da522cb227bbf46382/ydb/core/tx/datashard/backup_restore_common.h#L110-L119))
- пачка `[Import] Submitting resource broker task`

Рядом на Hive/узлах: reassign, нехватка памяти, `Terminate`, kill. Если `OnTabletDead` редкий, вариант B сумму не объясняет.

Отмена с SchemeShard тоже убивает загрузчик, но другим путём: [`TEvCancelRestore`](https://github.com/ydb-platform/ydb/blob/7efca2d27a099318b58883da522cb227bbf46382/ydb/core/tx/datashard/datashard.cpp#L4755-L4760) → [`TRestoreUnit::Cancel`](https://github.com/ydb-platform/ydb/blob/7efca2d27a099318b58883da522cb227bbf46382/ydb/core/tx/datashard/restore_unit.cpp#L93-L98). Лог на шарде: `Interrupted Restore operation` / `TBackupRestoreUnitBase::Abort` ([`backup_restore_common.h`](https://github.com/ydb-platform/ydb/blob/7efca2d27a099318b58883da522cb227bbf46382/ydb/core/tx/datashard/backup_restore_common.h#L64-L68)). Это конец операции, не её продолжение. Для пилы, которая доезжает до конца, такой лог без немедленного нового `Restore propose` той же операции — не подтверждение B.

### C. Косвенно: бэкап системных таблеток срывает SchemeShard или Hive

Имеет смысл только как причина варианта B (или остановки прогресса, которая на этой пиле не главное). Код 25.4 при ошибке снапшота по умолчанию ретраит бэкап, а при `FailBehaviour=TABLET_RESTART` роняет таблетку (`Y_TABLET_ERROR` в `FailBackup`).

**В логах SchemeShard и Hive, компонент локального бэкапа, в минуту зуба:**

- `Starting new backup`
- `Backup failed` / `Backup snapshot failed`
- `Scheduling backup retry`

Если этого нет, C закрыт, A и B смотреть независимо.

## Как закрыть минуту одного зуба

| Что всплеснуло в эту минуту | Вывод |
|---|---|
| `TEvConfigure` / `Apply ResourceBroker` на всех dynnode, нет пачки `Submitting resource broker task`, нет массового `OnTabletDead` | A |
| `OnTabletDead` на большинстве шардов, затем `Starting a operation` / `Submitting resource broker task` | B |
| `Starting new backup` / `Backup failed` на SchemeShard или Hive в ту же секунду, что и B | C как триггер B |
| только `[Import] Restarting import` и `S3 error`, порядок сотен | не пила (ретраи S3) |
| `cancel restore's tx` и операция уходит в `Cancelled`, нового `Restore propose` нет | отмена импорта; эту пилу не объясняет |
| `TIncrementalRestoreSrcActor` | это не данный ImportS3 |

## Провалы `DbDataBytes` после конца очереди

Смотреть отдельно, около 12:10 и 12:35, не смешивать с зубом очереди.

- Массовый `OnTabletDead` или дырка мониторинга: если вместе с байтами пропадает и CPU узла, отвалился узел или его скрейп; если CPU узла на месте, а байты таблеток нет — таблетки не отдают счётчик executor-а.
- Direct part import (abort незакоммиченных частей и GC) — только при включённом флаге и строках direct write в эту минуту, не в минуту зуба очереди.
- Компакция сама по себе провал на несколько ТБ с возвратом за минуту не делает.

## Что приложить к следующему разбору

Сначала два range query в том же Prometheus и в том же московском интервале, что и гладкий InFly:

```promql
sum(tablets_EnqueuedTasks{queue="queue_restore", database="/GPB/RC0_REPLICA"})
sum(tablets_FinishedTasks{queue="queue_restore", database="/GPB/RC0_REPLICA"})
```

И запрос панели CPU как в JSON дашборда, не «на глаз». Если оба гладкие, варианты A и B для этой пилы закрыты, логи узлов не нужны. Если провал остался в EnqueuedTasks или в CPU, тогда одна минута этого провала:

- SchemeShard: строки `TImport::TTxProgress` (`Restore propose`, `cancel restore's tx`, `cancelling`).
- 2–3 dynnode, на которых в этот момент жили шарды импорта: `OnTabletDead`, `Submitting resource broker task`, `Restarting import`, `TEvConfigure`, `Apply ResourceBroker`, `Starting new backup`.
- Строка версии из старта процесса, чтобы привязать прогон к тегу, а не к рассказу пользователя.
