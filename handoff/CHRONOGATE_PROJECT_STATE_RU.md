# CHRONOGATE — полное состояние проекта

**Дата:** 12.12.2026, 19:30 (UTC+5)
**Рабочая база:** V3.2 Dual Engine → разработка V3.3
**Репозиторий (локальный git в рабочей среде):**
- `master` — проверенное состояние: `28db42d`, все тесты зелёные;
- `wip/b2-lifecycle` — незаконченная работа (`5efc8c7`): только заголовки, сборка с ней не проходит.

**Сопутствующие файлы:**
- `CHRONOGATE_V3_3_source.zip` — код `master` и патч WIP-ветки;
- `CHRONOGATE_MUST_HAVE_ENGINEERING_ROADMAP_RU_r2.md` — техническое задание (редакция 2).

Этот файл — рабочая память проекта: что это за система, как она устроена, какие у неё данные, что уже сделано и проверено, что в работе, что запланировано и какие решения приняты. Всё, что помечено как проверенное, подтверждено командами и логами в этой сессии. Остальное помечено как план или предположение.

---

## 1. Цель и границы

CHRONOGATE — инструмент контроля временной целостности многосенсорных потоков для QNX SDP 8.0. Он отвечает на вопросы:
- когда было сделано каждое измерение;
- можно ли сравнивать измерения разных датчиков;
- какие наблюдения подтверждают нарушение;
- что затронуто нарушением;
- насколько обосновано заключение.

**Принцип «швейцарских часов»:** каждый механизм выполняет свою функцию, но все подчиняются одной математической модели и одним правилам.

**Два движка, оба сохраняются:**
1. **Temporal Integrity Monitor** — детерминированное ядро на C11. Нативный IPC QNX, последовательности и поколения, временные домены, возраст и перекос, сопоставление окон, ограниченные ресурсы. Работает только на наблюдение (observe-only).
2. **Temporal Intelligence & Resilience Engine** — офлайн-анализ на Python поверх проверенных артефактов прогона: контракты, граф зависимостей, инциденты, гипотезы, k-of-n, what-if.

**Чего система не заявляет:** не управляет оборудованием, не сертифицирована, не доказывает причинность, не гарантирует hard real-time.

### Конкурс: QNX Global Hackathon 2026
- **Срок подачи:** 15.12.2026, 14:00 EST, то есть 16.12.2026, 00:00 UTC+5.
- **Участник:** 19 лет, Узбекистан. Это допустимо: возраст 18+, Узбекистана нет в списке исключённых стран (Бразилия, Россия, Крым, Куба, Иран, КНДР и страны под полными санкциями OFAC). Источник — официальные правила на qnx.devpost.com/rules.
- **Требования к заявке:**
  - работающий проект для QNX 8.0; репозиторий должен показывать реальную сборку под QNX, а не упоминание в README;
  - инструкции с версией QNX, целевой платформой (QEMU допустим) и тулчейном;
  - указание, какие файлы и функции используют QNX;
  - видео до 3 минут на YouTube;
  - открытая лицензия;
  - описание улучшений после 02.11.2026.
- **Критерии оценки:** техническая реализация, дизайн, потенциальное влияние, инновации и креативность в использовании ИИ.
- **Категории:** пять основных; для CHRONOGATE подходит «Developer Tooling & Host Tools». Отдельная награда — «Best Use of QNX-specific Technologies».
- **Владелец решил** не урезать объём под срок: выполнять весь план по этапам.

---

## 2. Окружение и воспроизведение

| Компонент | Значение |
|---|---|
| Хост | Ubuntu 24.04, 2 ядра |
| Компиляторы | gcc 13.3 (ASan/UBSan работают), clang 18.1 (runtime санитайзеров нет — сборка с санитайзерами только через gcc) |
| Сборка | CMake 3.28, Ninja |
| Python | 3.13; z3-solver 5.5.0; hypothesis 6.173 |
| QNX | `qcc` отсутствует — всё нативное **BLOCKED** |

```sh
# Debug + ASan/UBSan
cmake -S . -B build -G Ninja -DCMAKE_C_COMPILER=gcc -DCG_SANITIZE=ON
cmake --build build -j2
UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 ASAN_OPTIONS=halt_on_error=1:detect_leaks=1 \
  ctest --test-dir build --output-on-failure -j2
# Release
cmake -S . -B build-rel -G Ninja -DCMAKE_C_COMPILER=gcc -DCMAKE_BUILD_TYPE=Release -DCG_SANITIZE=OFF
cmake --build build-rel -j2 && ctest --test-dir build-rel -j2
# Стенды рецензента (вне дерева исходников)
gcc -std=gnu11 -D_POSIX_C_SOURCE=200809L -O1 -g -fsanitize=address,undefined -Iinclude \
  handoff/v32_probe.c build/libcg_core.a -lm -o v32_probe
gcc ... handoff/v32_fuzz_split.c ... -o v32_fuzz_split && ASAN_OPTIONS=detect_leaks=0 ./v32_fuzz_split 3000
# Прогон и анализ
./build/cg_host_sim -c config/demo.conf -o logs/host_demo -r host_demo
./build/cg_runcheck logs/host_demo --host
python3 tools/analyze_run.py logs/host_demo --mode host
python3 tools/intelligence_run.py ...   # см. README
# QNX (когда будет SDP 8.0)
source ~/qnx800/qnxsdp-env.sh && make -C qnx && make -C qnx tests
BIN=./qnx/build/gcc_ntox86_64 sh scripts/run_qnx.sh run_001 config/demo.conf
```

---

## 3. Архитектура

### 3.1. Поток данных

```text
Сценарий (симулятор с инъекцией неисправностей) или записанный CSV
        │
cg_replay (QNX-процесс)        ── нативный IPC QNX: name_open / MsgSend ──►  cg_monitor (QNX-процесс)
  батчинг, бюджеты, повтор BUSY                                               name_attach / MsgReceive / MsgReply
  (core/cg_client.c, cg_budget.c)                                             таймер-импульсы, _PULSE_CODE_DISCONNECT
                                                                              │
                                         core: dispatch → core → sequence / clock / alignment
                                                                              │
                                RAM-кольцо событий → запись ПОСЛЕ MsgReply и на импульсах таймера
                                                                              │
         Артефакты прогона: events / windows / batches / ipc / scenario .csv, *_summary.json
                                                                              │
         cg_runcheck: опечатывает manifest.json (SHA-256), --verify проверяет неизменность
                                                                              │
         Python: analyze_run.py (строгий анализ) · plot_metrics.py (SVG) · intelligence_run.py (Intelligence)
```

Хостовый аналог: `cg_host_sim` прогоняет те же dispatch и core в виртуальном времени. Он проверяет логику и формат, но ничего не говорит о стоимости IPC QNX.

Супервизор `scripts/run_qnx.sh` ведёт фазы STARTUP → RUN → STOP → VALIDATE → FINALIZE с лимитами, останавливает процессы по PID (TERM, затем KILL) и выставляет итог COMPLETE, TIMEOUT, INTERRUPTED, INCOMPLETE или ERROR.

### 3.2. Механизмы Monitor (C11)

| Механизм | Где | Суть |
|---|---|---|
| Clock Engine | `core/cg_clock.c` | Домены `monotonic`, `linear` (t = raw·num/den + offset ± u) и `unknown`; порог `max_mapping_uncertainty` |
| Sequence Engine | `core/cg_sequence.c` | 8–64-битный wrap-around, окно перестановок, разрывы PENDING→CONFIRMED, поколения `boot_id` (только рост) |
| Alignment Engine | `core/cg_alignment.c` | Окно на каждую опору. Член группы даёт ближайший отсчёт в пределах допуска по event time; приоритет при равенстве — более ранний, затем с меньшей погрешностью |
| Uncertainty | clock + alignment | Возраст [A−u, A+u]; перекос [L, U] (§5) |
| Retention / Lifecycle | alignment | В V3.2 решения о хранении разнесены по четырём местам — источник N32-01. В V3.3 сводятся к одной функции |
| Deadline Manager | `core/cg_budget.c`, тайм-ауты окон | Общий дедлайн прогона и фазовые дедлайны клиента; исключающий дедлайн окна |
| Backpressure | `core/cg_core.c` | Атомарный приём батча; три политики: `backpressure` (adaptive), `strict_backpressure`, `drop_oldest` |
| IPC | `qnx/` | Нативный QNX: `name_attach`, `MsgSend/Receive/Reply/Error`, `timer_create`, `TimerTimeout`, `SIGEV_PULSE_INIT`, `_PULSE_CODE_DISCONNECT`, `_NTO_CHF_UNBLOCK` |
| Fault Injection | `simulator/cg_scenario.c` | Неисправности drop, duplicate, delay, reorder, restart, skew |
| Event Logger | `core/cg_log.c` | Кольцо в RAM; запись после ответа клиенту; бюджет дренажа |
| Evidence | `tools/cg_runcheck.c` | SHA-256 manifest, проверка инвариантов, COMPLETE только при успехе всех участников |

### 3.3. Протокол
Описан в `include/cg_protocol.h`: ABI зафиксирован `_Static_assert`. Сообщения: HELLO с дайджестом эффективной конфигурации (при несовпадении отказ до передачи данных), DATA-батчи, BUSY, FLUSH, STATS, SHUTDOWN (только `DEMO_SHUTDOWN=1`). Подробности — `docs/protocol.md`.

### 3.4. Intelligence (Python)
`tools/intelligence_run.py`:
- граф источники → группа → потребители (DAG, отказ при цикле);
- наблюдения по каждому источнику и группе;
- кластеры инцидентов по зазору `incident_gap_ns`;
- подсказки по типу события (таблица `DIRECT`, причинность UNCONFIRMED);
- наблюдаемый тренд возраста;
- what-if «источник недоступен» с декларативным k-of-n.

Ограничения: статус потребителя k-of-n не учитывает (S32-05); конкурирующих гипотез нет.

### 3.5. Целевая архитектура (из ТЗ, не реализовано полностью)
```text
Источники → версионированные адаптеры → единый клиентский автомат (C11)
→ Monitor (часы/эпохи/последовательности; жизненный цикл/приём/сопоставление;
  дедлайны/ресурсы/контракты; факты и журнал потерь)
→ неизменяемые артефакты + итоговая квитанция
→ граница проверки (независимые C- и Python-валидаторы; семантика доказательств)
→ Intelligence (TFPG; диагностика; k-of-n; симуляция восстановления и MILP; потоковый анализ)
Офлайн: оракул, SMT, model checking, property/differential/mutation-тесты, бенчмарки.
Опционально: физические модели, TDA, обучаемые модели, подписи.
```

---

## 4. Карта кода (`master`, строк)

| Каталог | Строк | Файлы |
|---|---|---|
| `core/` | 3453 | alignment 616, config 640, core 516, dispatch 322, summary 311, log 219, sequence 194, sha256 121, runio 105, client 101, events 89, time 77, budget 73, clock 69 |
| `include/` | 1485 | protocol 260, alignment 145, summary 142, types 136, config 120, core 114, dispatch 96, log 85, scenario 80, sequence 77, clock 46, emit 44, budget 39, client 30, time 27, sha256 25, runio 19 |
| `qnx/` | 1117 | cg_replay.c 601, cg_monitor.c 404, cg_qnx_util.h 39, Makefile |
| `host/` | 425 | cg_host_sim.c |
| `tools/` | 1956 | cg_runcheck.c 678, analyze_run.py 648, plot_metrics.py 280, intelligence_run.py 229, bench_summary.py 80, run_bounded.py 25, cg_monotime.c 16 |
| `simulator/`, `replay/` | 269 + 168 | генератор сценариев; CSV и батчинг |
| `scripts/` | 385 | run_qnx.sh 271, run_qnx_bench.sh 114 |
| `tests/` | ≈4070 | unit 2976, tools 766, e2e 178, script 148 |
| `handoff/` | — | аудиты V3.1/V3.2, стенды `v32_probe.c`, `v32_fuzz_split.c` |
| `docs/` | — | protocol, run_artifacts, target_validation, ADR 0001, свидетельства V3.1/V3.2 |

**Тесты CTest (35):**
- unit: client, summary, p1, swiss, budget, log и другие;
- e2e: normal, demo, demo_batched, p0_01 (×4), p0_06 devfull;
- runcheck_negative, determinism, run_qnx_script, run_qnx_bench;
- Python: analyze_run, analysis_budget, manifest_verify, plot_metrics, intelligence, strict_pressure;
- оракулы: alignment_oracle, skew_bounds_smt (новый).

---

## 5. Данные и модель

### 5.1. Конфигурации
INI, `config_schema = 1`. Секции `[monitor]`, `[scenario]`, `[domain N]`, `[source N]`, `[group N]`, `[fault N]`.

**`config/demo.conf`** (`normal.conf` — то же без неисправностей):
- monitor: tick 50 мс, overflow `backpressure`, `max_mapping_uncertainty` 1 мс; сценарий 10 с, seed 42;
- домены: 1 monotonic; 2 linear (scale 1000/1, offset 0, u = 1 мкс); 3 unknown;
- источники:

| ID | Имя | Домен | Частота | Задержка/джиттер | Seq | max_age | max_lateness | retention |
|---|---|---|---|---|---|---|---|---|
| 1 | IMU | 1 | 100 Гц | 1 мс / 200 мкс | 16 бит, старт 65400, reorder 32 | 20 мс | 15 мс | 1 с |
| 2 | RADAR | 2 | 20 Гц, фаза 2 мс | 5 мс / 1 мс | 8 бит, старт 200, reorder 16 | 50 мс | 20 мс | 2 с |
| 3 | GPS (опора) | 1 | 10 Гц | 40 мс / 2 мс | 32 бита | 100 мс | 0 | — |
| 4 | CAMERA | 3 (unknown) | 30 Гц | 8 мс | 32 бита | — | — | — |

- группа 1: reference = 3, members = IMU@5 мс, RADAR@30 мс, `max_skew` 20 мс, timeout 300 мс;
- неисправности: IMU drop×3 @300, IMU duplicate @450, IMU reorder @600, RADAR delay 150 мс @80, GPS skew 25 мс @70, RADAR restart → boot 2 @120, RADAR drop×11 @160.

**Ограничения памяти:**
- до 8 источников, 8 доменов, 2 группы, 7 членов в группе;
- буфер 256 отсчётов на источник (`CG_SOURCE_BUFFER_CAPACITY`), 32 открытых окна на группу;
- кольца лога ≈ 2 МБ, ядро ≈ 150 КБ.

### 5.2. Артефакты прогона
Полное описание — `docs/run_artifacts.md`:
- `events.csv` — все события;
- `windows.csv` — одна строка на окно: статус, причина закрытия, matched, pressure, skew и его границы;
- `batches.csv` и `ipc.csv` — соединяются по `(request_id, attempt)`;
- `scenario.csv`, `server_summary.json` (schema `chronogate.server_summary/2`), `client_summary.json` (`/2`), `manifest.json` (SHA-256 всех файлов), `run_status.txt` (не связан хешем с manifest).

### 5.3. Словари
- **События:** ACCEPT, DUPLICATE, GAP_PENDING, GAP_CONFIRMED, REORDERED, STALE_SEQUENCE, SEQ_AMBIGUOUS, SOURCE_RESTART, STALE_EPOCH, CLOCK_DOMAIN_UNKNOWN, CLOCK_MAPPING_UNCERTAIN, CLOCK_DOMAIN_MISMATCH, FUTURE_TIMESTAMP, AGE_EXCEEDED, AGE_UNCERTAIN, LATE_SAMPLE, QUEUE_OVERFLOW, BACKPRESSURE, SAMPLE_EVICTED, ALIGN_OK, SKEW_EXCEEDED, SKEW_UNCERTAIN, ALIGN_INCOMPLETE, WINDOW_ABORTED, MISSING_SAMPLE, NO_MATCH_IN_WINDOW, WINDOW_TIMEOUT, MEMBER_NOT_READY, SOURCE_SILENT, SOURCE_RECOVERED, SOURCE_NEVER_SEEN, UNKNOWN_SOURCE, INVALID_FRAME, CLIENT_DISCONNECTED.
- **Статус окна (измерение):** OK, SKEW_EXCEEDED, SKEW_UNCERTAIN, INCOMPLETE, ABORTED.
- **Причина закрытия:** READY, TIMEOUT, FLUSH, OVERFLOW, RESTART, DISCONNECT.

### 5.4. Измеренные результаты (12.12.2026)
- demo: 100 окон — 91 OK, 8 INCOMPLETE, 1 SKEW_EXCEEDED;
- normal: 100 окон, все OK;
- после исправления U результат окон идентичен V3.2: погрешности в демо нулевые, поэтому граница на них не влияет.

### 5.5. Математическая модель
- **Возраст:** A = t_arrival − t_capture. С погрешностью u истинный возраст лежит в [A−u, A+u]. AGE_EXCEEDED, если A−u > max_age; AGE_UNCERTAIN, если интервал пересекает max_age.
- **Перекос выбранного набора** из n ≥ 2 интервалов [l_i, h_i], где l = max(0, t−u), h = min(2⁶⁴−1, t+u):
  - L = max(0, max l_i − min h_i);
  - U = max по i ≠ j (h_i − l_j);
  - при n = 1 перекос равен 0;
  - обе границы точны для независимой интервальной модели.
- **Статус по лимиту M:** U ≤ M → OK; L > M → SKEW_EXCEEDED; иначе SKEW_UNCERTAIN.
- **Вердикт окна (V3.3):**

| Измерение | COMPLETE | PARTIAL | UNKNOWN |
|---|---|---|---|
| OK | PASS | INDETERMINATE | INDETERMINATE |
| SKEW_UNCERTAIN | INDETERMINATE | INDETERMINATE | INDETERMINATE |
| SKEW_EXCEEDED | FAIL | INDETERMINATE (нарушение выбранного набора сохраняется в статусе) | INDETERMINATE |
| INCOMPLETE / ABORTED | INDETERMINATE (полнота — отдельный контракт) | INDETERMINATE | INDETERMINATE |

- **Полезность отсчёта члена** со временем t и допуском τ. Здесь c — последняя закрытая опора, W_ref = последняя опора − её max_lateness:
  - EXCLUDED, если t + τ ≤ c: опоры ≤ c отвергаются кодом, отсчёт навсегда бесполезен;
  - CONTRACT_EXCLUDED, если t + τ < W_ref: его может выбрать только опора, нарушившая контракт;
  - иначе USEFUL.
- **Журнал потерь:** записи {t_lo, t_hi, count, reason ∈ RETENTION/EVICTED/OVERFLOW/CONTRACT, merged}. При переполнении сливаются две записи с одной причиной; интервал только расширяется, поэтому ложного COMPLETE не бывает.
- **Значимость потери для окна с опорой r:** dist(r, [t_lo, t_hi]) ≤ min(τ, d_sel), где d_sel — расстояние выбранного кандидата. Равенство считается значимым. CONTRACT-записи значимы только для окна, опора которого нарушила контракт.

---

## 6. Состояние находок аудита

| ID | Суть | Статус |
|---|---|---|
| S32-04 | U завышена до 2× (сравнение отсчёта с самим собой); оракул повторял ту же формулу | **HOST_VERIFIED** (коммит `28db42d`) |
| N32-01 | Поздний отсчёт члена выбрасывается без учёта; будущее окно даёт ложный «доказанный» SKEW_EXCEEDED при pressure = 0 | **IN PROGRESS** (B2, WIP-ветка); воспроизводится: `v32_probe`, fuzz — 742 окна, 37/157 потерь |
| — | Разделение измерения, полноты данных и вердикта | **IN PROGRESS** (B3, типы в WIP) |
| S32-02 | Валидаторы не сверяют вердикт окна с границами и `max_skew` | PROPOSED (B4) |
| S32-03 | Валидаторы C и Python расходятся вне `windows.csv` (106 из 600 мутаций в аудите) | PROPOSED (B4). Корпус аудита отсутствует; новый корпус будет помечен как новый |
| S32-06 | Остаточный traceback Python | PROPOSED (B4) |
| S32-05 | Статус потребителя игнорирует k-of-n | PROPOSED (E) |
| S32-01 | `strict_backpressure` обрывает прогон при пропадании опоры | PROPOSED (C). Воспроизводится: 5/5 BUSY |
| R32-01 | `--busy-deadline-ms 0` сменил смысл | PROPOSED (C). Воспроизводится: limit 0 → EXPIRED |
| R32-02 | `busy_retries` в хост-симуляторе считает ответы BUSY | PROPOSED (C) |
| N-01, N-02, N-03, S-05, S-06 | Прежние находки | По пробе ведут себя как исправленные в V3.2 |
| K-02/R-12/K-03/K-04/S-03/S-08 | Общий клиентский автомат; дайджест и provenance; UUID-поколения; writer; потоковая аналитика и квитанция | PROPOSED (C/D/F) |
| QNX target gates | Сборка, IPC, таймеры, супервизор, бенчмарк на QNX | **BLOCKED**: нет SDP 8.0 |

---

## 7. Что сделано в этой сессии (с доказательствами)

1. **Baseline V3.2 воспроизведён** на нетронутой копии (локальный git `2eb9fbf`):
   - CTest 34/34 с ASan/UBSan (gcc), 0 предупреждений; Release 34/34;
   - `test_swiss`: 1916 проверок;
   - `v32_probe` воспроизводит N32-01, S32-01, R32-01;
   - `v32_fuzz_split 3000`: 742 различающихся окна, все без pressure; 37/157 потерянных поздних отсчётов.
2. **Проверка недостающих материалов.** В архиве передачи нет `AGENTS.md`, `START_HERE_RU.md`, `PROJECT_MEMORY_RU.md`, `FILE_MAP_RU.md`, `DECISIONS_AND_TEST_GATES_RU.md`, `BASELINE_SHA256.tsv`, `ARCHIVE_INDEX_RU.md`, `SESSION_STATE_RU.md` и `_HISTORY_READ_ONLY/`. Источник правды до их появления — `CODEX_HANDOFF_RU.md`, аудит V3.2 и ТЗ r2. Пофайловая сверка хешей — BLOCKED.
3. **ТЗ, редакция 2** (`..._RU_r2.md`):
   - конкурсный трек;
   - проверяемое правило полезности и формат журнала потерь;
   - значимость потери и таблица вердикта;
   - арифметика U;
   - инструменты и лицензии (Z3 MIT, Hypothesis MPL-2.0, CBMC — проверить, UPPAAL некоммерческий, HiGHS MIT, OR-Tools Apache-2.0, liboqs MIT);
   - пересчитанный ожидаемый итог приёмки §6 (400 > 256);
   - `tracelogger`;
   - реестр заявлений.

   Формулы L и U сверены перебором на 20 000 случайных наборах: 0 расхождений.
4. **B1 — точная верхняя граница перекоса** (коммит `28db42d`):
   - `core/cg_alignment.c`: `cg_align_exact_upper()` — по два экстремума с идентификаторами, O(n); все вычитания неотрицательны по построению;
   - `tests/unit/test_p1.c`: регрессионный тест. На V3.2 он падал (SKEW_UNCERTAIN вместо ALIGN_OK), теперь проходит;
   - `tests/tools/test_alignment_oracle.py` переписан. Границы ищутся перебором допустимых истинных времён, без формулы. Добавлены пример из ТЗ (U = 100 при M = 150 → OK), точный порог и мутационная проверка: формула V3.2 обнаруживается в 232 случаях. Всего 4247 случаев, все совпадают с C;
   - `tests/tools/test_skew_bounds_smt.py` (новый): оптимумы Z3 на всём диапазоне uint64 (интервалы до 2³³, края 0 и 2⁶⁴−1). 302 случая, 338 доказанных оптимумов, C совпадает. Без z3 тест выходит с кодом 77 (SKIP), а не PASS;
   - итог: CTest 35/35 (ASan/UBSan); demo и normal не изменились.

---

## 8. В работе: B2/B3, ветка `wip/b2-lifecycle`

**Уже в заголовках** (`include/cg_types.h`, `include/cg_alignment.h`, `core/cg_events.c`):
- `cg_evidence_t` {COMPLETE, PARTIAL, UNKNOWN}, `cg_verdict_t` {PASS, FAIL, INDETERMINATE};
- флаги `CG_EVF_LOSS`, `CG_EVF_CONTRACT`, `CG_EVF_MERGED`, `CG_EVF_EARLY_CLOSE`;
- функция `cg_window_verdict(status, evidence)` — одно правило для C, валидаторов и оракула;
- поля записи окна: `evidence`, `verdict`, `evidence_flags`; `pressure` = LOSS или CONTRACT (совместимость);
- журнал потерь: `cg_loss_entry_t`, 32 записи на члена группы, причины RETENTION/EVICTED/OVERFLOW/CONTRACT; вместо прежнего кольца `lost_ring`;
- `cg_usefulness_t` {USEFUL, CONTRACT_EXCLUDED, EXCLUDED};
- контракт опоры в группе: `ref_max_lateness_ns`, `ref_latest_ns`; флаг `ref_late` у окна;
- статистика: `samples_lost[reason]`, `ledger_merges`, `ref_contract_violations`, `by_evidence`, `by_verdict`;
- API приёма: `cg_align_would_store`, `cg_align_room`, `cg_align_opens_window`, `cg_align_usefulness`.

**Осталось сделать в `core/cg_alignment.c` и `core/cg_core.c`:**
1. `classify()` и одно решение «хранить / выбросить молча / выбросить с записью в журнал» для всех путей:
   - поздний и непоздний приход;
   - хранение по сроку (retention);
   - переполнение. Порядок жертв: сначала EXCLUDED, затем CONTRACT, затем reclaimable (adaptive), затем oldest (drop_oldest).
2. Поздний, но полезный отсчёт сохраняется независимо от номера батча — это и есть исправление N32-01.
3. Учёт контракта опоры при её приходе: обновление W_ref, флаг `ref_late`.
4. Журнал: поглощение, слияние при переполнении, очистка недостижимых записей, сброс при рестарте и новой сессии.
5. Значимость потерь, флаг EARLY_CLOSE (OVERFLOW или DISCONNECT до прохода водяного знака) → evidence и verdict при закрытии окна.
6. Приём батча (`batch_fits`):
   - тот же предикат, что при фиксации;
   - опоры, которые не откроют окно, не резервируют отсчёты;
   - план строится во всех трёх политиках, включая `drop_oldest`.
7. Вывод: `windows.csv` (новые столбцы `evidence,verdict,evidence_flags`), счётчики в `server_summary.json` (схема `/3`), `cg_runcheck`, `analyze_run.py`, `intelligence_run.py`, `plot_metrics.py`, `bench_summary.py`, документация. Старые прогоны — только чтение, evidence UNKNOWN.
8. Тесты:
   - N32-01: обе перестановки, тот же и следующий батч, три политики;
   - перекрывающиеся окна, переполнение журнала, поздняя опора, дубликат, рестарт, точный дедлайн, BUSY без частичного приёма;
   - повтор `v32_probe` и `v32_fuzz_split`.

---

## 9. План (весь, по этапам)

| Этап | Содержание | Критерий завершения |
|---|---|---|
| **B. Verified Core** | B1 ✔; B2 жизненный цикл; B3 доказательность и вердикт; B4 общий формальный контракт валидаторов: C и Python независимы, корпус отрицательных случаев, без traceback; B5 эталонная модель жизненного цикла на Python для нескольких окон, дифференциальный split/batch-фаззинг с проверками, SMT bounded model (SAT на правиле V3.2, UNSAT на новом), контрпример → C-тест | Все P0-контрпримеры закрыты или честно блокируют релиз |
| **C. Native & Resource** | Единый клиентский автомат (состояния CONNECTING … UNKNOWN_OUTCOME; адаптеры часов, сна и транспорта); явные LIMITED/UNLIMITED/EXPIRED вместо двойного смысла нуля; раздельные `busy_replies` и `retry_attempts`; проверка ёмкости хранения (strict требует rate); тесты GPS blackout и несовместимой конфигурации; QNX — BLOCKED до SDP | Скриптовые тесты транспорта; поведение при перегрузке определено |
| **D. Evidence & Contracts** | Итоговая квитанция (run_id, schema, дайджест manifest, коды выхода, итоговый статус) с атомарной публикацией; DSL временных контрактов (ограниченный MTL: always, eventually, bounded response, freshness, max gap, completeness, k-of-n); потоковый верификатор длинных прогонов с квотами | Проверенная финальность; сравнение потокового и точного анализа |
| **E. Intelligence** | TFPG: типизированные узлы, времена распространения, AND/OR/k-of-n, узлы общих причин; гипотезы CONSISTENT/CONTRADICTED/UNKNOWN (SMT-совместимость); единая функция k-of-n (G/P); cut sets, доминаторы, λ₂ как дополнительная метрика; MILP-план восстановления (HiGHS) + независимая проверка + дискретно-событийная симуляция | Нет противоречий выводов; сравнение с перебором и жадным алгоритмом |
| **F. Advanced** | Калибровка часов (offset/drift; UNCALIBRATED/TRACKING/HOLDOVER/INVALID); адаптер UUID-поколений; подпись квитанции (интерфейс; Ed25519/ML-DSA вне ядра) | Измеримая польза; статусы доверия |
| **G. Research** | CUSUM/EWMA → TDA; RC-модель тепла; детерминированный экспертный маршрутизатор; MoE и диффузия — только как изолированные эксперименты | Только при подтверждённом преимуществе над базовыми методами |
| **QNX (параллельно)** | SDP 8.0 → `make -C qnx` → QEMU → `run_qnx.sh` → проба `_IO_CONNECT` → `tracelogger` для независимой сверки `ipc.csv` → бенчмарк | TARGET_VERIFIED |
| **Подача** | Публичный репозиторий, лицензия, README с QNX-инструкциями, `docs/CLAIMS.md`, видео < 3 мин, список улучшений после 02.11 | До 15.12 14:00 EST |

---

## 10. Решения

**Приняты:**
- Полный объём, без урезания под конкурс (владелец, 12.12).
- Формула U: осознанное изменение поведения. Окна с ненулевой погрешностью могут перейти из SKEW_UNCERTAIN в OK; доказанные FAIL не меняются.
- Вердикт неполного окна (INCOMPLETE) по контракту `max_skew` — INDETERMINATE; полнота окна — отдельный контракт (этап D).
- `pressure` сохраняется для совместимости и означает «значимая потеря или нарушение контракта опорой».
- Retention остаётся настраиваемым горизонтом. Полезный отсчёт, удалённый по retention, — учтённая потеря (RETENTION), а не скрытое удаление.
- Оракулы и SMT — только офлайн, опциональные зависимости CI; в Monitor решателя нет.

**Ждут подтверждения владельца:**
1. Новая версия схемы `windows.csv` и `server_summary/3`: старые прогоны только читаются, не пересчитываются.
2. Использовать W_ref (контракт задержки опоры) для исключения отсчётов. Альтернатива — только c (проще, больше памяти и больше учтённых потерь).
3. Ёмкость журнала потерь: 32 записи на член группы.
4. Публичная лицензия и имя репозитория для подачи.

---

## 11. Реестр заявлений (что можно говорить публично)

| Утверждение | Статус |
|---|---|
| Детерминированное C11-ядро проходит хостовый набор с ASan/UBSan и в Release | HOST_VERIFIED |
| Точные границы перекоса, проверенные перебором и Z3 | HOST_VERIFIED (B1) |
| Нативный IPC QNX | IMPLEMENTED, не TARGET_VERIFIED |
| Поздние отсчёты не теряются без учёта | KNOWN_LIMITATION до завершения B2 |
| Анализ причин | Подсказки по типу события; причинность UNCONFIRMED |
| k-of-n | Только в what-if (S32-05) |
| Hard real-time, сертификация, доказательство причин | Не заявляется |

---

## 12. Риски

- **QNX-код ни разу не компилировался:** ошибки сборки неизбежны, без SDP нативных результатов нет.
- **Объём плана — месяцы работы:** к сроку конкурса готовы будут не все этапы; незавершённое помечается PROPOSED или DEFERRED, а не «сделано».
- **Изменение схем** затрагивает все валидаторы и Intelligence одновременно: нужен один согласованный проход.
- **QEMU-тайминги** нельзя переносить на железо; перцентили — не WCET.

---

## 13. Следующая точная задача

1. Переключиться на `wip/b2-lifecycle`.
2. Переписать `core/cg_alignment.c` по §8, пункты 1–5, и `batch_fits` в `core/cg_core.c` (пункт 6).
3. Добавить тесты N32-01 (пункт 8), которые падают на `master` и проходят на ветке.
4. Полный CTest (ASan/UBSan + Release), `v32_probe`, `v32_fuzz_split 3000`; в отчёте зафиксировать, сколько различающихся окон осталось и по каким причинам.
5. Коммит B2, затем B3 (вывод, валидаторы, документация).

Параллельно у владельца: лицензия QNX Everywhere → SDP 8.0 → QEMU. Нужны ответы: Windows 10 или 11 и объём RAM.
