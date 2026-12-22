# Fuzz-харнессы декодеров

Каждый харнесс — это один `.cpp`, который заканчивается точкой входа
`FUZZ_ENTRY` (по умолчанию `LLVMFuzzerTestOneInput`, см. `fuzz_entry.hpp`).
Один и тот же исходник собирается в двух режимах:

- **clang + libFuzzer** (`DIGAMMA_BUILD_FUZZ=ON`, если линкуется
  `-fsanitize=fuzzer`) — каждая цель становится отдельным fuzz-исполняемым
  файлом `fuzz_<target>`;
- **без libFuzzer** (MSVC) — все цели собираются в один реплей-драйвер
  `dgm_fuzz_replay <target> <file-or-dir>...`, который прогоняет вход через ту
  же точку входа. Каталоги обходятся рекурсивно, так что весь seed-корпус
  реплеится одной командой.

## Цели

| target            | API                                                        | ограничение                                  |
|-------------------|------------------------------------------------------------|----------------------------------------------|
| `format_reader`   | `format::ArchiveReader::open(span)` + обход TOC/BLKX/PATHX/META | размер входа                               |
| `dglz_decompress` | `dglz::decompress(payload, expected_size, Config)`          | `max_block_size` = 16 MiB                    |
| `dglz2_decode`    | `dglz2::decompress(payload, expected_size, params, max)`    | `max_block_size` = 16 MiB                    |
| `lz_decode`       | `lz::decode_from_streams(streams, header)`                  | `uncompressed_size` ≤ 4 MiB                  |
| `rans_frame`      | `rans::read_frame` + `rans::decode`                          | `max_output` = 16 MiB                       |
| `uleb128`         | `util::decode_varint` и `lz::decode_uleb128`                 | размер входа                                |
| `stream`          | `DecompressStream`/`CompressStream`/`BatchDecoder` (`push`, `push_block`, `next`, `finish`) | `max_block_size`/`max_block_payload` из limit word |
| `lz_header`       | `lz::decode_header` (+ проверка round-trip)                  | размер входа                                |
| `media_payload`   | `media::decompress(payload, expected_size, params)`          | `max_block_size` = 16 MiB                   |

Лимиты обязательны: без них мутированное поле размера могло бы заказать
гигабайтную аллокацию и «креш» оказался бы OOM, а не багом декодера.

## Формат входа целей

- `format_reader`: весь файл — архив `.v6`.
- `dglz_decompress`: первые 4 байта (LE) задают `expected_size`; значение
  маскируется в `[1, 16 MiB]`, чтобы почти любой вход доходил до декодера, а не
  отбрасывался по размеру. Остальное — DGLZ payload.
- `dglz2_decode`: 24 байта codec-параметров DGLZ2 (`params.hpp`; невалидный
  блок заменяется значениями по умолчанию), затем `u32 expected_size` (LE,
  маскируется в `[1, 16 MiB]`) и DGLZ2 payload.
- `lz_decode`: преамбула `fuzz_inputs.hpp` — `u8` селектор `segment_shift`,
  `u8` флаги, `u32 uncompressed_size`, шесть `u32` длин потоков, затем байты
  потоков LIT, LL, ML, D0, D1, D2.
- `rans_frame`: необязательный 522-байтный дескриптор (`rans::read_descriptor`)
  и за ним substream frame. Если дескриптор не разобрался, таблица
  нормализуется из гистограммы самого входа, а число lane берётся из первого
  байта.
- `uleb128`: произвольные байты, в том числе с несколькими varint подряд.
- `lz_header`: первые 16 байт разбираются как LZ-header. Для принятого заголовка
  проверяется свойство: `encode_header` обязан вернуть те же 16 байт, а
  `num_segments()` согласоваться с полем в заголовке. Нарушение — `abort()`,
  то есть находка.
- `stream`: `u8` управляющий байт, опциональный `u32` limit word (LE) и байты
  потока. Биты управления: codec (DGLZ/DGLZ2), размер push-чанка (1/3/17/4096),
  retry сначала в буфер на 1 байт меньше нужного, tight-лимиты из limit word,
  режим (stream decode, compress round-trip, STORE через `push_block`,
  батч из трёх блоков). Инварианты: нет крешей, лимиты ограничивают память,
  успешно декодированный блок совпадает с блочным декодером на том же
  префиксе, сжатый поток распаковывается обратно.
- `media_payload`: первые 4 байта (LE) задают `expected_size`; значение
  маскируется в `[0, 16 MiB)`, чтобы почти любой вход доходил до разбора
  конверта, а не отбрасывался по размеру. Остальное — payload медиа-wrapper'а
  (`docs/MEDIA.md`); параметры кодека — значения DGLZ2 по умолчанию.

## Сборка и запуск

### MSVC (реплей)

```powershell
cmake -S . -B build/agent-fuzz -G Ninja -DCMAKE_CXX_COMPILER=cl -DDIGAMMA_BUILD_FUZZ=ON
cmake --build build/agent-fuzz
build\agent-fuzz\bin\dgm_fuzz_replay format_reader build\agent-fuzz\tests\fuzz\corpus\format_reader
```

Успех — код возврата 0 и пустой вывод. Крешем считается падение процесса
(исключение, `abort`, access violation, отчёт ASan).

### clang + libFuzzer (WSL/Linux)

```bash
cmake -S . -B build/fuzz -G Ninja \
      -DCMAKE_CXX_COMPILER=clang++ \
      -DDIGAMMA_BUILD_FUZZ=ON
cmake --build build/fuzz
build/fuzz/bin/fuzz_format_reader tests/fuzz/corpus/format_reader \
      -rss_limit_mb=2048 -timeout=25 -max_len=65536
```

По умолчанию цели собираются с
`-fsanitize=fuzzer,address,undefined`; набор сантизайзеров меняется через
`-DDIGAMMA_FUZZ_SANITIZERS=fuzzer,address,undefined`. UBSan на Windows в
clang-cl не поддерживается, поэтому ASan/UBSan-кампании имеют смысл в
WSL/Linux.

## Seed-корпус

Корпус не хранится в git: его генерирует `dgm_fuzz_corpus [output-root]` из
реальных артефактов кодировщиков (`tests/fuzz/corpus_gen.cpp`). Сборка с
`DIGAMMA_BUILD_FUZZ=ON` кладёт его в `<build>/tests/fuzz/corpus/<target>/`.
Чтобы держать корпус рядом с исходниками:

```powershell
build\agent-fuzz\bin\dgm_fuzz_corpus tests/fuzz/corpus
```

`tests/fuzz/corpus/` добавлен в `.gitignore`. Внутри:

- `format_reader`: пустой `.v6`-архив (`format::build_empty_archive`),
  усечённый архив, архив с битым футером, архив с хвостовыми байтами и архив с
  одним каталогом в TOC;
- `dglz_decompress`: сжатые DGLZ payload'ы (текст, случайные данные, паттерн,
  повторяющийся байт) с корректным префиксом размера и один усечённый payload;
- `dglz2_decode`: сжатые DGLZ2 payload'ы (текст, случайные данные, паттерн,
  повторяющийся байт) с корректной преамбулой параметров и размера и
  усечённые копии тех же payload'ов;
- `lz_decode`: LZ-векторы A–G и текст, закодированные `lz::encode`;
- `rans_frame`: валидный дескриптор + frame для текста, одного символа и
  случайных данных, плюс вход без дескриптора;
- `uleb128`: канонические, максимальные и некорректные LEB128-последовательности;
- `lz_header`: валидные заголовки (16-байтовые/64-кибибайтные сегменты, sparse
  mask, пустой блок) и заведомо битые (версия, reserved);
- `stream`: много-блочные потоки v1/v2, retry с коротким выходом, усечённый
  вход, STORE через `push_block`, батч из трёх блоков, tight limits и
  compress round-trip.
- `media_payload`: payload'ы медиа-wrapper'а (пустой вход, один байт, текст,
  случайные данные, паттерн, повторяющийся байт) с корректным префиксом
  размера и усечённые копии тех же payload'ов.

## Реплей найденного креша

```powershell
# MSVC (без санитайзеров: ошибки памяти могут не воспроизвестись)
build\agent-fuzz\bin\dgm_fuzz_replay <target> crash-<hash>

# clang + ASan/UBSan
build/fuzz/bin/fuzz_<target> crash-<hash>
```

Для реплея лучше собрать ASan-вариант в WSL: MSVC-драйвер ловит только явные
падения.

## CI

- Обычный `ctest` с `DIGAMMA_BUILD_FUZZ=OFF` (по умолчанию) ничего не меняет.
- С `DIGAMMA_BUILD_FUZZ=ON` в MSVC-режиме в `ctest` попадают
  `fuzz.replay.<target>` (реплей seed-корпуса) без ограничения по времени.
- Ночной smoke под clang+ASan/UBSan: 60 секунд на цель,
  `-max_total_time=60 -rss_limit_mb=2048 -timeout=25 -max_len=65536`, корпус
  кэшируется между запусками, артефакты крешей сохраняются через
  `-artifact_prefix=...`. Полноценные кампании запускаются вручную часами.

## Добавление цели

1. Создать `<name>.cpp` с `FUZZ_ENTRY`.
2. Добавить имя в `DIGAMMA_FUZZ_TARGETS` и пару `<name>=Fuzz<Name>` в
   `DIGAMMA_FUZZ_ENTRIES` в `tests/fuzz/CMakeLists.txt`.
3. Объявить `extern "C" int Fuzz<Name>(...)` в `fuzz_targets.cpp` и добавить
   запись в `kTargets`.
4. По желанию добавить seed'ы в `corpus_gen.cpp`.
