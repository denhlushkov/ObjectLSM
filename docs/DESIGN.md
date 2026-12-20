# Design Document: Embedded LSM-Tree Key-Value Storage Engine

## Метадані проєкту

- **Проєкт**: lsm-hdv (робоча назва)
- **Тип документа**: Архітектурний дизайн-документ і стратегія комплексного тестування ПЗ
- **Статус**: Реалізовано (M0–M5), див. розділ 9
- **Мова і стандарт**: C++20 (без зовнішніх бібліотек часу виконання чи СУБД)
- **Специфікація / Оракули**: Алгоритмічна модель LSM-Tree (Patrick O'Neil et al., 1996), власний блочний формат у стилі LevelDB (не читається LevelDB/RocksDB і не сумісний з ними, див. 9.2); оракули: in-memory модель на базі `std::map` і RocksDB (сканування діапазонів, D-02, див. 9.4).
- **Цільові метрики**: Алгоритмічне ядро ≥ 3 500 рядків коду (без урахування тестів і бенчмарків); Branch Coverage ядра ≥ 90%; Mutation Score ≥ 80% (для підсистем SkipList, SSTable, WAL, Compaction ≥ 85%).

---

## 1. Мета та опис проєкту

Проєкт є розробкою автономної вбудованої бібліотеки (Embedded Key-Value Storage Engine) мовою C++20, що реалізує парадигму Log-Structured Merge-tree (LSM).

Основна інженерна мета — забезпечення високої пропускної спроможності послідовного запису (high write-throughput) шляхом трансформації випадкових дискових операцій у послідовний асинхронний I/O потік (Append-Only WAL та незмінні SSTable файли).

Бібліотека компілюється як статична/динамічна бібліотека без сторонніх рантайм-залежностей і надає C++ API із семантикою get/put/delete/scan та гарантіями стійкості (Durability).

Проєкт проєктується з акцентом на комплексну верифікацію коректності: математичні інваріанти, Property-based тестування, фазинг бінарних парсерів та LLVM-мутаційне тестування граничних умов.

---

## 2. Межі проєкту (Scope & MVP)

### 2.1. Входить до MVP (In Scope)

1. **Write-Ahead Log (WAL)**:
   - Бінарне append-only логування операцій до їх фіксації в оперативній пам'яті.
   - Формат (розділ 4.1): заголовок файлу з magic і версією; запис — CRC32 запису, тип операції (Put/Delete), довжина ключа (`uint32`), довжина значення (`uint32`), CRC32 заголовка, корисне навантаження.
   - Механізм Crash Recovery Replay: послідовне відновлення стану після апаратного перезапуску або збою процесу. Обрізаний кінець останнього журналу (torn write) коректно завершує replay; пошкоджений запис усередині журналу, відсутній журнал або обрізаний журнал, після якого є пізніші записи, — `Open` повертає `Status::Corruption` і не змінює жодного файлу (9.2, п. 5 і 21).
2. **MemTable (Concurrent SkipList)**:
   - Власна реалізація SkipList із підтримкою ймовірнісного розподілу висоти вузлів (параметр *p* = 0.25, MaxLevel = 16).
   - Підтримка операцій `Put`, `Get`, `Delete` (маркери Tombstone) та двонаправлених ітераторів.
   - Політика заповнення (поріг пам'яті 4 МБ): переведення активної MemTable в Immutable MemTable з ініціалізацією фонового скидання на диск (Flush).
3. **SSTable Storage & Block Encoding (Sorted String Table)**:
   - Незмінні (Immutable) файли на диску з Data Blocks цільового розміру 4 КБ (блок закривається, щойно його розмір досягає цілі, тож він буває трохи більшим, а одне велике значення дає один великий блок) та Index Block.
   - Префіксне стиснення / Delta Encoding для ключів всередині блоків даних для мінімізації розміру.
   - **Bloom Filter**: власний бітовий фільтр для кожного SSTable файлу з *k* хеш-функціями для відсікання зайвих звернень до диска з ймовірністю хибнопозитивного спрацьовування < 1%.
   - **Block Cache**: LRU-кеш нестиснених блоків у пам'яті для оптимізації частих читань.
4. **Compaction Engine (Дворівневе злиття)**:
   - Фонова дворівнева (Level 0 → Level 1) компакція на базі алгоритму K-way Merge (пріоритетна черга з мінімальним елементом `std::priority_queue`).
   - Фізичне видалення застарілих версій ключів; Tombstone видаляється лише там, де під ним не може залишитися старішої версії ключа (на останньому рівні, 9.2).
5. **Public Engine API**:
   - Методи: `Open(path, Options, &db)`, `Close()`, `Put(key, value)`, `Status Get(key, std::string* value)` (`NotFound`, якщо ключа немає), `Delete(key)`, `NewIterator()` / `Scan(start_key, end_key)` з діапазоном `[start_key, end_key)`, `Sync()`. Ключі та значення передаються як `std::string_view` (розділ 5).

### 2.2. Поза межами проєкту (Out of Scope)

- Мережеві протоколи, RPC, клієнт-серверна архітектура або сокети.
- Мова запитів SQL, вторинні індекси, схеми таблиць та реляційні зв'язки.
- Розподілений консенсус (Raft / Paxos) та шардування між вузлами.
- Багатоверсійне управління транзакціями (MVCC) зі знімками (Snapshot Isolation) поза межами читання актуальної версії.

### 2.3. Модель конкурентності та безпека потоків (Thread Safety Contract)

- **Багатопотоковий доступ до StorageEngine (Single-Writer / Multiple-Readers або Thread-Safe Facade):**
  - `Put`, `Delete`: потокобезпечні (Thread-safe). Захищаються внутрішнім м'ютексом на рівні запису в WAL та заміни активної MemTable. Завдяки Concurrent SkipList операції запису в пам'ять можуть бути lock-free або fine-grained locked, проте послідовність у WAL синхронізується для забезпечення лінеаризованого порядку транзакцій.
  - `Get`: повністю lock-free / non-blocking відносно читачів. `Get` та ітератори закріплюють (pin) поточні MemTable, Immutable MemTable і версію списку файлів без м'ютекса: вони копіюють один `shared_ptr` із `LockFreeSharedPtr` (hazard pointers, `src/util/lock_free_ptr.h`). Читач не чекає ні на письменника, ні на іншого читача, ні на фонову роботу, навіть якщо інший потік зупинено посеред такої самої операції. Номер послідовності читач бере після закріплення (9.2, п. 14). Читання з MemTable та SSTables є потокобезпечним для будь-якої кількості потоків.
  - Читання таблиць проходить через два спільні кеші — блоків і відкритих файлів. Їхні таблиці захищено короткими м'ютексами, під якими немає вводу-виводу. Чекати читачеві доводиться в одному випадку: коли одночасно читаються вже `max_open_files` файлів (9.2, п. 22).
  - Усі методи можна викликати одночасно, також поки інший потік викликає `Close`. Лише знищувати об'єкт рушія можна тоді, коли всі виклики повернулися.
  - MemTable заморожує (робить Immutable) лише письменник, під тим самим м'ютексом, під яким пише в неї, тож запис і заморожування не перетинаються.
- **Фонові потоки рушія:**
  - Один фоновий потік виконує по черзі і Flush (скидання Immutable MemTable у L0 SSTable), і Compaction (злиття L0 → L1 за алгоритмом K-way Merge); flush має пріоритет. Читачі й письменники координуються з ним через версіонування списку активних файлів (`Version` за `shared_ptr` + журнал змін MANIFEST).

---

## 3. Архітектура та життєвий цикл даних

### 3.1. Конвеєр запису (Write Pipeline)

1. Користувач викликає `db.Put(key, value)` або `db.Delete(key)`.
2. Запис серіалізується, розраховується контрольна сума CRC32, і він додається в кінець поточного файлу WAL (`NNNNNN.log`) з опційним викликом `fsync`.
3. Запис додається до in-memory структури `MemTable` (SkipList).
4. Якщо розмір `MemTable` (байти, зайняті записами, 9.2, п. 26) досягає `options.write_buffer_size`:
   - Поточна `MemTable` позначається як `Immutable MemTable`.
   - Поточний WAL-файл синхронізується і закривається, створюється новий. MANIFEST записує остаточний розмір закритого журналу і номер нового ще до першого запису в ньому (9.2, п. 21).
   - Створюється нова активна `MemTable`.
   - Фоновий потік скидає `Immutable MemTable` у новий файл `.sst` нульового рівня (Level 0), будуючи Index Block та Bloom Filter, і записує новий файл у MANIFEST; старий WAL після цього видаляється.

### 3.2. Конвеєр читання (Read Pipeline)

1. Пошук ключа в активній `MemTable`. Якщо знайдено — повернення значення (або `NotFound`, якщо Tombstone).
2. Пошук в `Immutable MemTable` (якщо вона очікує на скидання).
3. Пошук у SSTable файлах від найновішого до найстарішого:
   - Перевірка входження ключа у `BloomFilter` SSTable-файлу (якщо 0 — файл пропускається).
   - Бінарний пошук у завантаженому `IndexBlock` для знаходження зміщення (offset) потрібного блоку даних.
   - Звернення до `LRU Block Cache`: якщо блоку немає — дискове зчитування та збереження в кеш.
   - Бінарний/лінійний пошук всередині 4 КБ блоку даних.
4. Повернення знайденого значення або помилки `Status::NotFound`.

`Scan` та ітератори зливають (K-way merge) обидві MemTable, таблиці L0, чий діапазон ключів перетинається з діапазоном сканування, і весь L1 як одну впорядковану послідовність: таблиця L1 відкривається, лише коли сканування до неї доходить (9.2, п. 23).

### 3.3. Модулі ядра та оцінка обсягу коду

| Модуль | Відповідальність та алгоритмічний зміст | Оцінка (рядків коду) |
|---|---|---|
| `memtable/` | Багатозв'язний SkipList, вузли з різними рівнями покажчиків, генерація висоти, безпечні ітератори. | 650 |
| `wal/` | Append-only бінарний запис, обчислення CRC32, розбір сегментів, Crash Replay парсер. | 450 |
| `sstable/` | Генерація незмінних файлів, Delta/Varint енкодинг, бінарний Index Block, парсер SST. | 850 |
| `filter/` | Bloom Filter: подвійне хешування (Murmur3), бітова матриця, конструювання та валідація. | 300 |
| `cache/` | LRU Block Cache: комбінація хеш-таблиці та двобічно зв'язного списку з eviction політикою. | 350 |
| `compaction/` | K-way Merge ітераторів, дворівнева компакція, garbage collection застарілих версій і tombstones. | 700 |
| `db/` | Оркестрація життєвого циклу DBImpl, координування фонових потоків `std::jthread`, публічний API. | 450 |
| **Разом ядро** | **Суто алгоритмічний код (без урахування тестів і бенчмарків)** | **~3 750** |

---

## 4. Специфікація бінарного формату зберігання

### 4.1. Формат запису WAL (Write-Ahead Log Record)

WAL-файл починається з 8-байтового заголовка: magic `"LSML"` (4 байти) і версія формату `uint32` LE (= 2; рушій читає також версію 1, див. 9.2, п. 2). Далі йдуть записи; кожен запис має наступну байтову структуру (уточнено під час реалізації, див. 9.3):

- **Record CRC32** (4 байти, зміщення 0): IEEE 802.3 контрольна сума байтів [4, 13) запису (тип і довжини), ключа та значення.
- **Record Type** (1 байт, зміщення 4): `0x01` для PUT, `0x02` для DELETE (Tombstone), `0x03` для BATCH (лише у версії 2; довжина ключа дорівнює 0).
- **Key Length** (4 байти, Little-Endian, зміщення 5).
- **Value Length** (4 байти, Little-Endian, зміщення 9; для DELETE дорівнює 0).
- **Header CRC32** (4 байти, зміщення 13): контрольна сума байтів [0, 13). Читач перевіряє її до того, як використати довжини, тож пошкоджена довжина дає `Corruption`, а не хибний «обрізаний кінець».
- **Key Data** (Key Length байтів, ≤ 64 КіБ).
- **Value Data** (Value Length байтів; ключ + значення ≤ 64 МіБ).

Запис BATCH містить записи одного `WriteBatch`; відновлення застосовує їх усі або жодного. Його значення (≤ 256 МіБ, `kMaxBatchSize`) — `count` (`uint32` LE, ≥ 1) і стільки ж елементів `тип (1 байт: 0x01 PUT або 0x02 DELETE) | довжина ключа uint32 | довжина значення uint32 | ключ | значення` з тими самими правилами й межами, що й для записів PUT і DELETE; після останнього елемента нічого немає. Елементи отримують послідовні номери послідовності; читачі бачать пакет лише після того, як опубліковано номер останнього.

Межі розмірів ключа, значення й пакета визначено в одному місці (`include/lsm/options.h`), їх перевіряють і письменник, і читач.

### 4.2. Математичні формули підсистем

#### 4.2.1. Масштабування Bloom Filter

Оптимальна кількість хеш-функцій *k* та необхідна кількість бітів на ключ *m/n* для досягнення цільової ймовірності хибнопозитивного спрацьовування *p* ≤ 0.01 (1%):

```
m/n = -ln(p) / (ln(2))² ≈ 9.59 ⇒ 10 bits/key
k   = (m/n) * ln(2) = 10 * 0.69315 ≈ 7 hash functions
```

Для уникнення додаткових обчислень використовується подвійне хешування за формулою Кірша-Мітценмахера:

```
g_i(x) = h_1(x) + i * h_2(x)  (mod m),  i ∈ [0, k-1]
```

де *h₁(x)* та *h₂(x)* — дві 64-бітні половини 128-бітного значення MurmurHash3 (варіант x64_128).

#### 4.2.2. Оцінка висоти SkipList

Імовірність досягнення висоти *h* для вузла при ймовірнісному параметрі *p* = 0.25:

```
P(Height = h) = (1 - p) * p^(h-1)
```

Математичне сподівання кількості порівнянь при пошуку в SkipList з *N* елементами:

```
E[Search Steps] = O(log_(1/p)(N) / p) = O(log N)
```

### 4.3. Формат файлу SSTable (.sst)

Файл складається з послідовності блоків:

1. **Data Block 0 ... N**: Масив відсортованих пар ключ-значення цільового розміру (за замовчуванням 4096 байтів; блок закривається, щойно досягає цілі). Включає масив зміщень (restarts) для швидкого бінарного пошуку з Delta Encoding.
2. **Filter Block**: Серіалізований Bloom Filter для всіх ключів файлу.
3. **Index Block**: Зберігає для кожного Data Block його граничний ключ (найбільший ключ у блоці) та BlockHandle (offset + size).
4. **Footer** (фіксовані 56 байтів у самому кінці файлу, версія формату 2; уточнено під час реалізації, див. 9.3):
   - Filter Block Handle (offset: `uint64`, size: `uint64`; size 0 — фільтра немає).
   - Index Block Handle (offset: `uint64`, size: `uint64`).
   - Версія формату (`uint32` = 2), прапорці (`uint32`, біт 0: фільтр побудовано за user key), ідентифікатор компаратора (`uint32`, CRC32 від `Comparator::Name()`), CRC32 футера (`uint32`, за байтами [0, 44)).
   - Magic Number (8 байтів): константа `0xDB47534D5F4B5631`; на диску це байти `31 56 4B 5F 4D 53 47 DB` (`"1VK_MSG"` і `0xDB`).

Кожен блок (data, filter, index) супроводжується 4-байтовим трейлером із CRC32 його вмісту.

---

## 5. C++ API та інтерфейси

Інтерфейс уточнено під час реалізації (повні коментарі-контракти — у `include/lsm/*.h`):

```cpp
namespace lsm {

enum class StatusCode {
    kOk = 0,
    kNotFound = 1,
    kCorruption = 2,
    kIOError = 3,
    kInvalidArgument = 4,
    kNotSupported = 5,  // файл новішої версії формату (не те саме, що пошкоджений)
    kAlreadyExists = 6, // умовний запис в ObjectStore: об'єкт уже є
    kFenced = 7         // базу без каталогу перехопив інший записувач (9.2, п. 30)
};

class [[nodiscard]] Status {
public:
    static Status OK();  // а також NotFound(), Corruption(), IOError(), ...
    bool ok() const;
    bool is_not_found() const;
    bool is_corruption() const;
    bool is_io_error() const;
    bool is_invalid_argument() const;
    bool is_not_supported() const;
    std::string to_string() const;
};

struct Options {
    size_t write_buffer_size = 4 * 1024 * 1024;     // 4 MB MemTable
    size_t block_size = 4 * 1024;                   // 4 KB: цільовий розмір Data Block
    size_t block_cache_capacity = 32 * 1024 * 1024; // 32 MB LRU Cache
    int bloom_bits_per_key = 10;                    // ~1% false positive; 0 — без фільтра
    bool sync_wal = false;                          // Synchronous fsync on Put
    // Розширення: block_restart_interval, verify_checksums, comparator, env,
    // create_if_missing, error_if_exists, level0_compaction_trigger,
    // level0_stop_writes_trigger, target_file_size, cache_shard_bits,
    // max_open_files. Межі кожної числової опції записано поруч із нею в
    // include/lsm/options.h; перевіряє їх Open (InvalidArgument), модулі нічого
    // не «виправляють».
    // object_store, object_prefix: таблиці — об'єкти сховища (9.2, п. 29).
    // Порожній шлях з object_store — база без каталогу; wal_upload_interval_ms —
    // як довго запис чекає в пам'яті на завантаження своєї групи (9.2, п. 30).
    // Сховища: NewMemObjectStore, NewLocalObjectStore і NewS3ObjectStore
    // (include/lsm/s3_object_store.h; 9.2, п. 31).
    // object_gc_delay_ms — через скільки видаляється сміття (9.2, п. 32);
    // read_only, replica_refresh_ms, checkpoint — репліка (9.2, п. 33, 34).
    // Кеш на диску — обгортка сховища NewCachedObjectStore (9.2, п. 37).
};

// Помилки «липкі»: після першої помилки status() не OK, Valid() == false.
// key()/value() вимагають Valid().
class Iterator {
public:
    virtual ~Iterator() = default;
    virtual bool Valid() const = 0;
    virtual void SeekToFirst() = 0;
    virtual void Seek(std::string_view target) = 0;
    virtual void Next() = 0;
    virtual std::string_view key() const = 0;
    virtual std::string_view value() const = 0;
    virtual Status status() const = 0;
};

class StorageEngine {
public:
    static Status Open(const std::string& db_path, const Options& options,
                       std::unique_ptr<StorageEngine>* db);
    virtual ~StorageEngine() = default;

    virtual Status Put(std::string_view key, std::string_view value) = 0;
    virtual Status Delete(std::string_view key) = 0;
    // Атомарно: читання бачить усі записи пакета або жодного, відновлення
    // після збою повертає всі або жодного (розширення, include/lsm/write_batch.h).
    virtual Status Write(const WriteBatch& batch) = 0;
    // OK і *value, або NotFound (ключа немає чи його видалено).
    virtual Status Get(std::string_view key, std::string* value) = 0;

    // Ключі з [start_key, end_key) (кінець не входить), стан на один момент
    // під час виклику. end_key "" — найменший ключ, тож діапазон порожній.
    virtual std::unique_ptr<Iterator> Scan(std::string_view start_key,
                                           std::string_view end_key) = 0;
    virtual std::unique_ptr<Iterator> NewIterator() = 0;  // без меж
    virtual Status Sync() = 0;   // fsync поточного WAL
    virtual Status Close() = 0;  // повертає першу фонову помилку, якщо була

    // Обслуговування та тестові хуки (розширення): FlushMemTable(),
    // CompactAll(), GetStats(), CheckInvariants().
    // База без каталогу (розширення, 9.2, п. 33–35): Refresh() репліки,
    // CreateCheckpoint(name), DeleteCheckpoint(name), ListCheckpoints(&names)
    // і статичний CloneCheckpoint(options, source_prefix, name).
};

} // namespace lsm
```

### 5.2. Поведінка Iterator при паралельних або послідовних модифікаціях (Put/Delete)

- **Семантика знімка (Snapshot-like View):**
  - При виклику `db.Scan(start_key, end_key)` або `db.NewIterator()` створюється ітератор, прив'язаний до фіксованої послідовності версій: він бачить усі записи до одного моменту між викликом і поверненням і жодного пізнішого (9.2, п. 14).
  - Якщо інші потоки (або той самий) роблять `Put`/`Delete` після створення ітератора: ітератор не гарантує відображення нових змін, зроблених після його створення, але гарантує валідність пам'яті (Memory Safety) — він не падає в UB/Segfault і повертає консистентний зріз даних.
    *(оскільки SSTable файли на диску є Immutable, а вузли у SkipList керуються через atomic-покажчики/shared_ptr або tombstone-маркери, активний ітератор захищений від руйнування внутрішнього стану).*
- **Інвалідація під час Compaction:**
  - Файли SSTable, які читає відкритий ітератор, утримуються через `std::shared_ptr` (або механізм Reference Counting файлових дескрипторів). Навіть якщо фоновий потік компакції злив ці файли й створив нові, старі файли не видаляються фізично з диска доти, доки ітератор не буде знищено (destructor звільняє ref-count).
- **Час життя:**
  - Ітератор утримує все, що читає, тож працює й після `Close`, і після знищення рушія. Якщо базу відкрито знову, новий рушій може видалити таблиці, потрібні старому ітератору, і тоді той завершиться помилкою. `Env` і `Comparator` з опцій мають пережити рушій та всі його ітератори.

---

## 6. Стратегія тестування ПЗ

### 6.1. Матриця методів та інструментів тестування

| Рівень | Метод | Інструменти | Мета та об'єкт перевірки |
|---|---|---|---|
| L1 | Unit Testing | Google Test | Ізольована перевірка окремих алгоритмів (SkipList, Bloom Filter, LRU Cache, бінарне кодування). |
| L2 | Property-Based Testing | RapidCheck | Генерація тисяч випадкових операцій та перевірка математичних інваріантів. |
| L3 | Differential Testing | RocksDB C++ / `std::map` | Паралельний прогін довільних послідовностей на нашому рушії та еталонних оракулах. |
| L4 | Fuzzing | LLVM libFuzzer | Подача деформованих/битих бінарних блоків SSTable та WAL для перевірки надійності обробки помилок та відсутності UB/Segfault. |
| L5 | Fault Injection | Mock VFS / Linux syscall interception | Симуляція раптових падінь живлення (Crash Recovery) та відмов диска (ENOSPC, EIO). |
| L6 | Mutation Testing | Mull (LLVM IR) | Вимірювання живучості мутантів (інжекція помилок у бінарний пошук, обчислення CRC, compaction). |
| L7 | Dynamic Analysis & Sanitizers | Valgrind, ASan/UBSan/TSan | Перевірка відсутності витоків пам'яті, UB, гонитв даних (data races) та невалідних доступів до пам'яті під навантаженням. |
| L8 | Benchmarking & Performance | Google Benchmark, perf | Вимірювання Throughput (ops/sec) для читання/запису, латентності операцій (p50, p99) та оцінка деградації при компакції. |

### 6.2. Каталог перевірок та інваріантів (L1–L5)

#### L1: Модульні тести (Google Test)

- **U-01**: SkipList — коректність вставки, пошуку та видалення на випадкових 100 000 ключах; перевірка коректності порядку ітератора.
- **U-02**: Bloom Filter — перевірка 0% False Negatives (якщо ключ додано, фільтр ніколи не повертає false) та емпіричний вимір False Positive Rate (≤ 1.2% при 10 бітах/ключ).
- **U-03**: LRU Block Cache — витіснення найменш використовуваних сторінок при перевищенні ліміту пам'яті; повторний доступ оновлює позицію.
- **U-04**: SSTable Builder & Reader — валідація формату, читання магічного числа, правильність розпакування Delta-кодованих блоків.
- **U-05**: WAL Logger — перевірка коректності обчислення CRC32 та виявлення зміненого байтика у тілі запису.

#### L2: Property-Based тестування (RapidCheck)

- **P-01** (Round-trip інваріант блоку): `decodeBlock(encodeBlock(entries)) == entries` для будь-яких валідних відсортованих наборів ключів і значень.
- **P-02** (Інваріант читання після видалення): Для будь-якої послідовності операцій над ключем *k*: якщо останньою операцією був `Delete(k)`, то `Get(k)` гарантовано повертає `Status::NotFound`.
- **P-03** (Монотонність ітератора): Для довільних збережених даних результат виклику `Scan(start, end)` повертає послідовність *k₁ < k₂ < ... < kₙ*, де кожен ключ строго більший за попередній згідно з лексикографічним порядком.
- **P-04** (Інваріант Compaction): Множина пар ключ-значення, видима через `Scan()` до запуску процедури компакції, строго еквівалентна множині після її завершення.

#### L3: Диференційне тестування

- **D-01**: Створюється тестовий harness, який генерує випадкові ланцюжки з *N* = 50 000 операцій (Put, Get, Delete, Scan). Кожна операція паралельно надсилається до нашого LSM-рушія та до `std::map<std::string, std::string>`. Після кожної операції стан результатів та повернених значень звіряється на 100% відповідність.
- **D-02**: Звірка поведінки range scan з RocksDB при граничних умовах (пустий діапазон, діапазон за межами наявних ключів, ключі однакового префіксу).

#### L4: Фазинг (LLVM libFuzzer)

- **F-01** (SSTable Parser Fuzzing): Генерація спотворених байтових послідовностей у Data Blocks, Index Blocks та Footer. Рушій зобов'язаний повертати `Status::Corruption` і в жодному разі не допускати Heap-buffer-overflow, Segmentation fault або Undefined Behavior.
- **F-02** (WAL Replay Fuzzing): Подача обрізаних та пошкоджених файлів журналів із рандомними бітовими зсувами. Replay повинен відновлювати записи до першого битого сегмента з помилкою CRC і коректно зупинятися без падіння процесу.

#### L5: Fault Injection та Crash Consistency

- **FI-01** (Torn Write Replay): Симуляція аварійного завершення процесу посеред запису блоку WAL (запис половини байтів). Перевірка, що після виклику `Open()` відновлюються всі транзакції до моменту обриву.
- **FI-02** (Disk Full Handling): Симуляція повернення системою помилки `ENOSPC` під час скидання Immutable MemTable на диск. Рушій не повинен втрачати дані з пам'яті й зобов'язаний повернути зрозумілий статус помилки користувачу.

#### L6: Мутаційне тестування (Mull)

- **M-01** (SkipList Boundaries): Інжекція мутацій в оператори порівняння (`<` на `<=`, пропуск оновлення рівнів `forward[i]`). Тести U-01 та P-03 зобов'язані впасти.
- **M-02** (Bloom Filter Logic): Зміна коефіцієнтів у формулі подвійного хешування Кірша-Мітценмахера або масок бітового масиву. Тест U-02 зобов'язаний зафіксувати сплеск False Negatives.
- **M-03** (Binary Search in SST): Мутація умов виходу (`low <= high`) та розрахунку середини блоку `mid`. Тести P-01 та U-04 зобов'язані провалитися.
- **M-04** (Tombstone Pruning): Видалення умови перевірки маркера видалення під час K-way merge. Тести P-02 та P-04 зобов'язані зафіксувати повернення видаленого ключа.

#### L7: Динамічний аналіз та Concurrency (ASan, TSan, UBSan)

- **S-01** (Memory Sanitization): Прогін усього набору тестів під AddressSanitizer та LeakSanitizer — відсутність use-after-free, heap-buffer-overflow та витоків пам'яті.
- **S-02** (Data Race Detection): Запуск 16 паралельних потоків (суміш Put, Get, Delete та активних ітераторів Scan) під ThreadSanitizer — 0 гонитв даних при доступі до MemTable та файлових дескрипторів.
- **S-03** (Undefined Behavior): Виконання операцій бінарної серіалізації чисел Little-Endian та розрахунку CRC32 під UBSan — відсутність знакових переповнень і невалідних бітових зсувів.

#### L8: Продуктивність та регресія (Google Benchmark)

- **B-01** (Sequential Write Throughput): Вимірювання пропускної спроможності запису батчами (цільовий throughput: ≥ 150 000 ops/sec).
- **B-02** (Random Read Latency): Оцінка затримок випадкового читання з холодного та гарячого кешу (вимірювання метрик p50, p99).
- **B-03** (Compaction Overhead): Оцінка впливу фонового K-way merge на деградацію затримок читання.

---

## 7. Гейти якості (Quality Gates & CI/CD)

- **G-01 (Coverage Gate)**: Branch Coverage ядра ≥ 90%, Line Coverage ≥ 92% (вимірюється через llvm-cov / lcov).
- **G-02 (Mutation Score Gate)**: Загальний показник стійкості до мутацій у Mull ≥ 80% (для компонентів `sstable/`, `memtable/`, `wal/` ≥ 85%). Кожен мутант, що вижив, повинен бути або вбитий новим тестом, або документований як еквівалентний.
- **G-03 (Sanitizers Clean)**: 100% тестів проходять перевірку Valgrind, AddressSanitizer (ASan), UndefinedBehaviorSanitizer (UBSan) та ThreadSanitizer (TSan) без жодного попередження.
- **G-04 (Non-crashing Fuzzing)**: Щонайменше 1 година безперервного фазингу libFuzzer на корпусі пошкоджених файлів без падінь.

---

## 8. Графік реалізації (Milestones)

```
M0: Каркас проєкту & CI
 └──> M1: MemTable & WAL (RapidCheck)
       └──> M2: SSTable, Bloom Filter & LRU
             └──> M3: Compaction & API (Differential)
                   └──> M4: Fuzzing & Core Size Verification
                         └──> M5: Mutation Testing & Final Release
```

- **M0**: Каркас проєкту CMake/CTest, інтеграція Google Test, Clang Sanitizers та CI на GitHub Actions.
- **M1**: Реалізація `MemTable` (SkipList) та бінарного `WAL` з тестами інваріантів RapidCheck (P-01, P-02).
- **M2**: Реалізація `SSTable Builder`, `Block Parser`, `Bloom Filter`, `LRU Cache`.
- **M3**: Реалізація `Compaction Engine` (K-way merge), публічний API `Scan`/`Put`/`Get`/`Delete`, диференційні тести проти `std::map`, багатопотокові стрес-тести під TSan.
- **M4**: Інтеграція фазингу libFuzzer та підрахунок чистого коду ядра (гейт ≥ 3 500 рядків).
- **M5**: Прогін мутаційного тестування Mull, дотискання тестів до Mutation Score ≥ 80%, фінальний звіт і підготовка до захисту.

---

## 9. Стан реалізації (Implementation Status)

> Розділ додано під час реалізації. Де розділи 1–8 залишали деталь відкритою або суперечили самі собі, рішення записано тут (9.2, 9.3), а відповідні місця розділів 1–8 виправлено з посиланням сюди. Решта розділів 1–8 — початковий план; відхилення від нього перелічено в 9.7.

### 9.1. Етапи M0–M5

| Етап | Що реалізовано | Код | Стан |
|---|---|---|---|
| M0 | CMake/CTest, Google Test, RapidCheck, опція `LSM_SANITIZE` (ASan/UBSan/TSan), CI на GitHub Actions | `CMakeLists.txt`, `tests/CMakeLists.txt`, `.github/workflows/ci.yml` | виконано |
| M1 | Arena, конкурентний SkipList (*p* = 1/4, MaxLevel = 16, двонаправлений ітератор), MemTable з tombstone-ами та політикою flush, WAL writer/reader | `src/util/`, `src/format/`, `src/memtable/`, `src/wal/` | виконано |
| M2 | Delta/Varint блоки з restart points, SSTable builder/reader, Bloom filter (Murmur3 + Kirsch-Mitzenmacher), шардований LRU block cache, кеш відкритих файлів, flush MemTable → L0 SSTable, абстракція файлової системи `Env` (реальна ФС + in-memory) | `src/sstable/`, `src/filter/`, `src/cache/`, `src/db/builder.*`, `include/lsm/env.h`, `src/env/` | виконано |
| M3 | MANIFEST і CURRENT (`VersionEdit`, `VersionSet`), K-way merge (`MergingIterator` на `std::priority_queue`), `CompactionIterator`, компакція L0 → L1 з розбиттям виходу за `target_file_size`; `StorageEngine` (`DBImpl`): окремий WAL на кожну MemTable, названий у MANIFEST, один фоновий потік для flush і компакції, відновлення з перевіркою повноти журналів, читання без м'ютекса, ітератор зі знімком і межами діапазону, видалення застарілих файлів, блокування каталогу | `src/db/`, `src/compaction/`, `src/util/lock_free_ptr.h`, `include/lsm/db.h` | виконано |
| M4 | 5 цілей libFuzzer з оракулами статусу (`wal_reader`, `block`, `table`, `version_edit`, `recovery`), автономний драйвер мутацій для запуску тих самих цілей у ctest; підрахунок коду ядра | `fuzz/` | виконано |
| M5 | Гейт покриття G-01 (llvm-cov) у CI; гейт Mull G-02 у CI: по одній job на модуль, кожна падає нижче свого порога (9.5); job `valgrind` (G-03); тести з перехопленням системних викликів (`lsm_syscall_tests`); порівняння сканувань із RocksDB (D-02); бенчмарки B-01…B-03; інструменти для реального середовища: `lsm_cli` (ручна робота з базою), `lsm_crashtest` (реальне знищення процесу-письменника і перевірка відновлення), `lsm_soak` (тривале навантаження на диску з оракулом `std::map`) | `scripts/coverage.sh`, `scripts/valgrind.sh`, `mull.yml`, `bench/`, `tools/`, `.github/workflows/ci.yml` | виконано |

**Обсяг коду.** Ядро (`src/` і `include/`, 70 файлів): 6 691 рядок коду без порожніх рядків і рядків-коментарів (8 847 рядків усього) — гейт M4 (≥ 3 500) виконано. Для порівняння: тести — 12 459 рядків коду, фазинг — 631, бенчмарки — 207, інструменти — 1 124.

| Модуль | Рядків коду |
|---|---|
| `src/db/` | 2 228 |
| `src/sstable/` | 1 039 |
| `src/env/` | 818 |
| `src/util/` | 637 |
| `src/memtable/` | 400 |
| `src/cache/` | 392 |
| `src/wal/` | 352 |
| `src/compaction/` | 299 |
| `src/format/` | 165 |
| `src/filter/` | 138 |
| `include/lsm/` | 223 |

**Тести.** на Linux ctest запускає 618 тестів: 584 тести Google Test (`lsm_tests`), 6 тестів із перехопленням системних викликів (`lsm_syscall_tests`), 20 властивостей RapidCheck (`lsm_property_tests`), 5 прогонів цілей фазингу з автономним драйвером (`fuzz_<ціль>_smoke`, від 1 500 до 20 000 мутацій кожен) і 3 прогони інструментів на реальній файловій системі (`tools_crash_loop_smoke`: 8 знищень процесу; `tools_soak_smoke`: 20 000 операцій; `tools_cli`: команди `lsm_cli`). На Windows — 602: без тестів, які потребують POSIX. З `-DLSM_WITH_ROCKSDB=ON` додаються 3 порівняння з RocksDB (D-02). Невдалу властивість RapidCheck можна відтворити: `RC_PARAMS="seed=<seed з виводу>" build/tests/lsm_property_tests`.

### 9.2. Рішення, зафіксовані під час реалізації

Кожне рішення перевіряє названий тест.

1. **Сумісність формату.** Формат лише в стилі LevelDB і не читається LevelDB/RocksDB: контрольна сума — CRC-32 IEEE 802.3 (не CRC-32C з маскуванням), трейлер блоку без байта стиснення, футер з версією, прапорцями та ідентифікатором компаратора. Що правильно, вирішує розділ 4, а не код: `TableTest.MagicNumberKnownAnswer`, `FooterFieldsKnownAnswer`, `FirstDataBlockKnownAnswer`, `BlockTest.LayoutKnownAnswer`, `WalTest.RecordLayoutKnownAnswer`, `FileHeaderKnownAnswer`, `VersionEditTest.KnownAnswerForCounters` — очікувані байти виписано вручну з розділів 4.1, 4.3 і 9.3.
2. **Версії форматів.** WAL має заголовок файлу з версією, таблиця — версію у футері. Файл іншої версії дає `Status::NotSupported`, а не `Corruption`, тож відновлення відрізняє чужий формат від пошкодження (`WalTest.OtherFormatVersionIsNotSupported`, `TableTest.OtherFormatVersionIsNotSupported`, `UnknownFlagIsNotSupported`). Версія 2 WAL додала записи BATCH (4.1); письменник пише версію 2 (також MANIFEST), читач читає версії 1 і 2, а у файлі версії 1 тип `0x03` невідомий. Тож рушій відкриває бази попередньої версії, а попередня версія відмовляє базі, яку вже відкривав новий рушій, з `NotSupported`, а не з `Corruption` (`WalTest.Version1LogIsRead`, `BatchInAVersion1LogIsAnUnknownType`, `FileHeaderKnownAnswer`).
3. **Файл записує, як його створено.** Футер таблиці містить прапорець «фільтр за user key» та ідентифікатор компаратора; MANIFEST — ім'я компаратора. Відкриття іншим компаратором чи в іншому режимі фільтра дає `InvalidArgument` (`TableTest.OtherComparatorIsInvalidArgument`, `OtherFilterModeIsInvalidArgument`, `VersionSetTest.OtherComparatorIsInvalidArgument`, `EngineTest.OtherComparatorIsRejectedAtOpen`).
4. **Номери послідовності не зберігаються у WAL.** Рушій ніколи не дописує в наявний журнал: кожна MemTable і кожен `Open` починають новий WAL-файл. Запис MANIFEST після flush одночасно фіксує нову таблицю, номер першого живого WAL (`log_number`) і `last_sequence`. Replay призначає номери від `last_sequence + 1` у порядку файлів і записів, тож вони не перетинаються з номерами в таблицях, а вже скинутий у таблицю журнал не відтворюється повторно (`EngineTest.SequenceNumbersContinueAcrossReopen`, `ReopenReplaysTheWal`, `RecoveryFlushesALargeLogIntoSeveralTables`). Останній запис отримує номер 2⁵⁶ − 1; наступний `Put` дає `InvalidArgument`, а WAL, у якому записів більше, ніж лишилося номерів, — `Corruption` під час `Open` (`SequenceNumbersEndAtTheMaximum`, `ReplayPastTheLastSequenceNumberIsCorruption`).
5. **Відновлення після `Corruption` у WAL.** Правило: `Open` відновлює підтверджені записи до якогось моменту без пропусків; бракувати можуть лише останні, які обірвав збій. Пошкоджений запис усередині журналу (помилка CRC, невідомий тип, DELETE зі значенням, довжина понад межі) — `Open` повертає `Corruption` з іменем файлу і не змінює жодного файлу; рішення лишається за користувачем (`EngineTest.DamagedWalRecordFailsOpenAndChangesNothing`, ціль фазингу `recovery`). Обірваний запис (torn tail) приймається: це запис, обрізаний кінцем файлу, або кінець журналу з самих нульових байтів будь-якої довжини, також журнал із самих нулів (файл виріс, а блоки не записані). Він можливий лише в останньому журналі, де є записи: якщо після обірваного журналу інший журнал містить запис, це `Corruption` (`ReplayLogsTest.TornTailOfTheNewestLogIsAccepted`, `TornLogFollowedByEmptyLogsIsAccepted`, `TornLogFollowedByAWriteIsCorruption`). Нулі, за якими йдуть ненульові байти, і запис, частину якого замінено нулями, — `Corruption`: такий кінець не відрізнити від пошкодження (`WalTest.ZeroFilledTailIsTornTail`, `LogOfZerosIsTornTail`, `ZerosFollowedByDataAreCorruption`, `EngineTest.TornWalTailIsRecoveredAndLaterWritesSurvive`). Обрізання найновішого журналу ззовні не відрізнити від обірваного запису; `Close` не записує в MANIFEST його розмір.
6. **Межі розмірів.** Ключ ≤ 64 КіБ, значення ≤ 64 МіБ − 64 КіБ; межі визначено один раз (`include/lsm/options.h`) і їх однаково перевіряють `Put`, WAL writer і reader, MemTable і TableBuilder; запис рівно на межі приймається (`WalTest.RecordAtTheLimitsIsWrittenAndRead`, `EngineTest.SizeLimitsAreInvalidArgumentAndNotSticky`, `ValueOfTheMaximumSizeIsAccepted`, `MemTableTest.ValueAtLimitIsAccepted`, `TableTest.EntryAtTheSizeLimitsIsAccepted`). Межі — константи формату, а не налаштування: у файлах їх не записано, а довжина понад межу читається як пошкодження. `Put` і `Delete` з довшим ключем дають `InvalidArgument`, а `Get` — `NotFound`: такого ключа ніхто не міг записати, тож відповідь правильна (`EngineTest.GetOfAKeyAboveTheLimitIsNotFound`). Межами `Scan` можуть бути й довші рядки (`EngineScanTest.BoundsMayBeLongerThanTheLongestKey`). Запис MANIFEST описує всі таблиці, по два ключі кожна, тому для нього межа інша — 4 ГіБ, скільки вміщує поле довжини (`ManifestSizeTest.RecordMayBeLargerThanTheLargestValue`). Зміщення всередині блоку — 32-бітні, тому `block_size` не може перевищувати 1 ГіБ.
7. **Розмір блоку — цільовий,** не фіксований (2.1, 4.3).
8. **Сигнатура `Get`:** `Status Get(std::string_view key, std::string* value)`, `NotFound` для відсутнього або видаленого ключа (2.1, 5).
9. **Точкові пошуки всередині рушія** повертають `LookupResult` {`kFound`, `kDeleted`, `kNotPresent`}: «видалено — зупинись» і «немає тут — шукай далі» більше не кодуються одним `NotFound`. `Status` — лише для помилок (`MemTableTest.TombstoneAnswersDeletedNotNotPresent`, `BuilderTest.LookupInFlushedTableFindsTombstone`, `TableProperty.LookupAtEverySnapshotMatchesTheVersionModel`).
10. **Кеш і запис, більший за шард.** Такий запис не кешується, наявне відображення того самого ключа видаляється, решта записів лишається; сумарне використання ніколи не перевищує ємності (`LRUCacheTest.OversizedEntryIsRejectedAndOthersStay`, `OversizedReplacementRemovesOldMapping`, `UsageNeverExceedsCapacityAfterAnyInsert`, `LRUCacheProperty.BoundedUsageAndRecentEntryPresent`). Кожна таблиця має власний вигляд кешу з приватним ідентифікатором (`TableProperty.TwoTablesOnOneCacheReturnTheirOwnData`).
11. **WAL writer після відмови.** Відмова в неприпустимому записі (`InvalidArgument`) нічого не пише й не є липкою; помилка запису чи `fsync` — липка (`WalTest.RefusedRecordIsNotSticky`, `DiskFullErrorIsSticky`, `FailedSyncOfSyncedWriterIsSticky`).
12. **Хто заморожує MemTable:** письменник, під м'ютексом запису (2.3).
13. **Контракт ітератора.** Помилки липкі; `key()`/`value()` вимагають `Valid()`. Правило стосується і помилки, яка сталася один раз і зникла: ітератор лишається недійсним, тримає першу помилку й більше не читає файлів. Кожен ітератор перевіряє це в одному місці (`Kinds/IteratorErrorTest.ErrorThatOccursOnceStays` — таблиця, рівень, злиття, компакція, рушій; також `CraftedBlockTest.ErrorsAreSticky`, `TableTest.IteratorErrorIsStickyAcrossSeeks`, `MergingIteratorTest.ChildErrorStopsTheMergeAndIsSticky`).
14. **`Scan` і знімки.** `Scan(start, end)` повертає `[start, end)`, порожній діапазон, якщо `end <= start`; `Seek` не виходить за межі. `end` = `""` — найменший ключ, тож діапазон порожній, а сканування без верхньої межі — це `NewIterator()` і `Seek` (`EngineScanTest.EmptyEndKeyGivesAnEmptyRange`). Читання (`Get`, `Scan`, `NewIterator`) бачить стан на один момент між викликом і поверненням: усі записи до цього моменту і жодного пізнішого; запис, який повернувся до початку читання, завжди серед них. Для цього читач спершу закріплює MemTable і таблиці, а вже потім бере номер послідовності: компакція лишає тільки найновішу версію ключа, тож зі зворотним порядком читач міг би знайти в таблицях лише версії, новіші за його номер, і не побачити живий ключ (`EngineConcurrencyTest.KeyThatIsNeverDeletedIsAlwaysFound`, `EngineProperty.P02_…`, `P03_…`). Ітератор тримає через `shared_ptr` усе, що читає: MemTable, таблиці, кеші й компаратор внутрішніх ключів. Тому він працює після `Close` і після знищення рушія, а файл таблиці, яку злила компакція, видаляється лише після того, як його відпустить останній читач (`EngineScanTest.IteratorKeepsCompactedTablesAlive`, `IteratorOutlivesTheEngine`, `IteratorThatOutlivesTheEngineDeletesObsoleteTables`). Час життя `Env`, компаратора користувача й повторне відкриття — розділ 5.2.
15. **Фонова помилка липка.** Після невдалого flush, компакції, запису у WAL чи `Sync` кожен запис повертає ту саму помилку, бо рушій не знає, що з журналу довговічне. Фоновий потік після помилки не починає нової роботи, а потоки, що чекали, прокидаються з цією помилкою (`EngineFaultTest.FlushThatAlwaysFailsIsTriedOnce`, `CompactionThatAlwaysFailsIsTriedOnce`, `EngineHeldCompactionTest.WalErrorWakesTheThreadsThatWait`). Читання тривають, `Close` повертає помилку, а наступний `Open` відновлює все, що є у WAL (`EngineFaultTest.FailedFlushStopsWritesAndReopenRecoversThem`, `FailedSyncIsStickyAndReopenRecovers`). `Close` синхронізує WAL і повертає помилку цього `fsync`, перериває очікування `FlushMemTable` і `CompactAll` (`EngineHeldCompactionTest.CloseEndsTheWait…`). Після `Close` кожен виклик, також `CheckInvariants` і повторний `Close`, дає `InvalidArgument`, навіть після фонової помилки; виняток — `GetStats`, який не має статусу й повертає останній стан (`EngineTest.CloseReportsAFailedWalSync`, `CloseIsFinal`, `CallsAfterCloseAreInvalidArgumentAfterAnErrorToo`).
16. **Пошкоджена таблиця.** `Get` і скани, яким потрібен пошкоджений блок, повертають `Corruption`; інші читання й записи тривають. Компакція, що читає пошкоджену таблицю, стає фоновою помилкою (`EngineTest.DamagedTableFailsOnlyTheReadsThatNeedIt`, `CompactionTest.InputCorruptionFailsTheCompaction`).
17. **Контракт `Env` і модель збоїв.** Контракт — таблиця в `include/lsm/env.h`: що повертає кожен виклик для файлу, каталогу, нового імені, шляху без каталогу і шляху через файл. `NotFound` означає «такого імені немає», усе інше — `IOError`. Обидві реалізації проходять один параметризований тест (`BothEnvs/EnvContractTest.*`; `EveryCallOnEveryKindOfPath` перевіряє кожну клітинку таблиці) і властивість `EnvProperty.MemEnvBehavesLikeTheFileSystem`. Відключення живлення моделює `PowerCutEnv`: після збою лишається вміст кожного файлу на момент його останнього `Sync` і записи каталогу на момент останнього `SyncDir`, а від несинхронізованих даних — нічого, випадковий префікс або префікс, далі заповнений нулями. Гарантії:
    - з `sync_wal = true` кожен підтверджений запис переживає відключення живлення;
    - з `sync_wal = false` після успішного `Sync()` переживають усі попередні записи, також записи попередніх MemTable;
    - після збою процесу (ОС зберігає записане) переживає кожен підтверджений запис;
    - нові таблиці, MANIFEST і CURRENT публікуються атомарно й довговічно: запис у `NNNNNN.tmp` → `Sync` → перевірка повторним відкриттям → `rename` → `SyncDir`;
    - файл, який не вдалося створити до кінця, рушій одразу видаляє (`WriteFileAtomicallyTest.*`, `WriteStringToFileTest.FailedWriteLeavesNoFile`, `VersionSetTest.ManifestThatCannotBeWrittenIsRemoved`, `EngineTest.FailedLogCreationAtOpenLeavesNoFile`, `FailedLogCreationFailsOneWriteOnly`). Лишаються тільки файли, які MANIFEST або CURRENT уже може називати: зайві з них видаляє наступний `Open`. Перед видаленням рушій закриває файл, бо Windows відкритих файлів не видаляє; `FaultInjectionEnv` вимагає цього на кожній системі.

    Перевірка: `EngineCrashTest.EveryCrashPointKeepsTheAcknowledgedWrites` (відключення живлення перед кожною змінювальною операцією ФС навантаження з flush, компакціями, зміною WAL і MANIFEST, у трьох варіантах долі несинхронізованих даних; відновлений стан — рівно підтверджені записи, плюс щонайбільше запис, що виконувався в момент збою), `EveryCrashPointKeepsTheWritesBeforeSync`, `EngineDurabilityTest.SyncCoversWritesOfEarlierMemTables`, `BuilderTest.FlushedTableSurvivesPowerCut`, `WriteFileAtomicallyTest.*`.
18. **Компакція.** Два рівні: L0 (результати flush, діапазони можуть перетинатися) і L1 (відсортований, без перетинів). Компакція бере всі файли L0 (коли їх ≥ `level0_compaction_trigger` або за `CompactAll`) і всі файли L1, що перетинаються зі спільним діапазоном **усіх** файлів L0 (`CompactionTest.PickUsesTheRangeOfEveryLevel0File`, `PickTakesExactlyTheOverlappingLevel1Files`), залишає найновішу версію кожного ключа і видаляє tombstone-и: L1 — останній рівень, а всі старіші версії ключа є серед вхідних файлів. Flush tombstone-и зберігає. Компакція починається, щойно в L0 стає `level0_compaction_trigger` файлів; коли їх `level0_stop_writes_trigger`, запис, якому потрібна нова MemTable, чекає на компакцію (`CompactionTest.*`, `CompactionIteratorTest.*`, `EngineTest.TombstoneIsDroppedOnlyAtTheLastLevel`, `WritesWaitWhileLevel0IsFull`, `CompactionStartsWhenLevel0ReachesTheTrigger`, `EngineHeldCompactionTest.WritesWaitWhileLevel0IsAtTheStopTrigger` — тут компакцію тримає хук читання `FaultInjectionEnv`, тож очікування гарантоване, а не залежить від таймінгу). Невдача будь-якого виклику ФС під час компакції не змінює ні файлів, ні списку файлів (`CompactionTest.EveryFailedCallLeavesNoOutput`, `VersionSetTest.EveryFailedCallOfLogAndApplyIsRecoverable`).
19. **Опції** перевіряються один раз у `Open` (`InvalidArgument`); `env == nullptr` означає `Env::Default()`; модулі нічого не «виправляють». Межі кожної опції записано поруч із нею в `options.h`; `bloom_bits_per_key` — від 0 до 64. Відхиляється й поєднання, за якого жоден `Open` не міг би вдатися: `error_if_exists` без `create_if_missing` (`EngineTest.OptionsOutOfRangeAreInvalidArgument`, `EngineOptionBoundsTest.EveryOptionAtItsSmallestValue`, `EveryOptionAtItsLargestValue`, `BloomFilterTest.PolicyTakesBitsPerKeyWithinTheBounds`).
20. **Каталог бази.** Файл `LOCK`: другий `Open` того самого каталогу дає `IOError` (`EngineTest.SecondOpenFailsWhileTheDatabaseIsLocked`). Рушієві належать лише імена, які він сам пише: номер із щонайменше шести цифр без зайвих нулів і відоме розширення (9.3). Решту файлів — `notes.txt`, а також `9.log`, `5.tmp` — він не читає, не враховує і не видаляє (`FileNameTest.RejectsForeignNames`, `EngineFilesTest.FilesOfOtherProgramsAreIgnoredAndKept`). Під час `Open` видаляються залишки збою (таблиці, яких не називає MANIFEST, і файли `NNNNNN.tmp`), а номери знайдених файлів ніколи не використовуються повторно (`EngineTest.LeftoversOfACrashAreRemovedAtOpen`, `VersionSetTest.RecoveryContinuesAtTheNextFileNumber`, `NumbersOfAppliedFilesAreNotReused`). **Каталог без `CURRENT`**, у якому є файл `.log` або `.sst` рушія, — це база, що втратила `CURRENT`: `Open` повертає `Corruption` і нічого не змінює. Сам лише MANIFEST лишається після першого `Open`, який не вдався, тож такий каталог — нова база (`EngineFilesTest.MissingCurrentIsCorruptionForEveryOpenMode`, `ManifestWithoutTablesAndLogsIsANewDatabase`). Якщо `Open` не зміг оновити MANIFEST, створені ним файли лишаються, бо зміна могла вже стати довговічною; їх прибере наступний `Open` (`EngineTest.FailedManifestUpdateAtOpenIsRepairedByTheNextOpen`).
21. **Журнали в MANIFEST.** MANIFEST називає кожен живий WAL: номер — коли файл створено, ще до першого запису в ньому, і остаточний розмір — коли журнал закрито. Тому `Open` помічає, що журнал зник, обрізаний або підмінений, і повертає `Corruption` з його іменем (`ChooseLogsTest.MissingNamedLogIsCorruptionWithItsName`, `ReplayLogsTest.ClosedLogOfAnotherSizeIsCorruption`, `EngineFilesTest.MissingFileIsCorruption`, `SwappedFilesAreCorruption`). Журнал, якого MANIFEST не називає, створено перед самим збоєм, і він порожній; якщо в ньому є запис, то MANIFEST втратив свій кінець, і це теж `Corruption` (`ReplayLogsTest.UnnamedLogMustBeEmpty`, `EngineFilesTest.FileCutAtAnyLength` обрізає кожен файл бази на кожній довжині). MANIFEST старішої версії журналів не називає; тоді відтворюються всі журнали від `log_number` (`ChooseLogsTest.ManifestsOfOlderVersionsNameNoLogs`, `EngineTest.ManifestThatNamesNoLogsIsAccepted`).
22. **Відкриті файли.** Одночасно відкрито не більше `max_open_files` таблиць (за замовчуванням 256) і ще щонайбільше шість службових файлів. `FileCache` закриває файл, який найдовше не читали, і відкриває його знову за потреби; межа строга: якщо читаються всі відкриті файли, наступний читач чекає. Індекс і фільтр кожної живої таблиці лишаються в пам'яті (`FileCacheTest.*`, `EngineTest.MaxOpenFilesLimitsTheOpenTables`, `EngineStdEnvTest.ManyTablesUnderALowLimitOfOpenFiles` — справжній ліміт процесу на Linux). Скільки файлів дозволяє процесу система, повідомляє `Env::MaxOpenFiles` (на Linux — м'яка межа `RLIMIT_NOFILE`), і таблиці займають щонайбільше половину: решта лишається програмі, тож і зі стандартними опціями база відкривається під низьким `ulimit -n` (`EngineTest.TablesTakeAtMostHalfOfTheFilesTheSystemAllows`, `EngineStdEnvTest.DefaultOptionsFitTheLimitOfOpenFiles`, `StdEnvTest.MaxOpenFilesIsTheLimitOfTheProcess`).
23. **Вартість сканування.** L1 у злитті — один ітератор, який двійковим пошуком знаходить таблицю і відкриває наступну лише за потреби, а таблиці L0 поза діапазоном `Scan` пропускаються. Тож сканування одного ключа читає блоки однієї таблиці L1, скільки б їх не було (`EngineReadCostTest.*`, `LevelIteratorTest.*`).
24. **Компаратор, для якого різні байти рівні.** Bloom filter хешує байти ключа, тож для порядку без урахування регістру він помилково відкинув би інше написання. Компаратор повідомляє через `EqualKeysHaveEqualBytes()`, чи рівні ключі завжди мають однакові байти; за замовчуванням — ні, і тоді фільтри не будуються і не використовуються: це коштує зайвого читання блоку, але не дає хибної відповіді (`EngineTest.EqualKeysWithDifferentBytesAreOneKey`, `EngineModelTest.MatchesStdMapWhenEqualKeysDifferInBytes`).
25. **Внутрішній ключ перевіряється в кожній збірці.** Пошук, якому передали ключ користувача замість внутрішнього, — помилка в коді рушія. `InternalKeyComparator::Compare` і `ExtractUserKey` перевіряють довжину ключа також у збірці Release і зупиняють процес із повідомленням, а не повертають хибне «не знайдено» (`InternalKeyDeathTest.KeyWithoutATagStopsTheProcess`, `SearchKeyDeathTest.UserKeyAsTheTargetStopsTheProcess`). Це одне порівняння чисел на виклик. Окремий тип для внутрішніх ключів не введено: блоки, таблиці й ітератори працюють з обома видами ключів, і майже кожен інтерфейс довелося б мати двічі.
26. **Розмір MemTable** — це байти, зайняті записами, а не виділена пам'ять: арена виділяє блоки по 4 КіБ, і порожня MemTable не має рахуватися повною, коли `write_buffer_size` менший за блок (`ArenaTest.*`, `MemTableTest.SmallestWriteBufferHoldsSeveralEntries`, `FlushIsDueExactlyAtTheWriteBufferSize`).
27. **Що рушій не виявляє.** Якщо хтось змінить вміст таблиці й перерахує CRC, то помилку структури блоку рушій помітить, а неправильний порядок ключів або змінені біти фільтра — ні: порівнювати сусідні ключі довелося б у кожному читанні. Випадкове пошкодження знаходить CRC, а кожну таблицю, яку пише сам рушій, перед публікацією перевіряє `VerifyTableFile`: порядок ключів, їх кількість, межі й фільтр (`VerifyTableFileTest.*`).
28. **Пакети записів (`WriteBatch`, розширення).** Пакет — один запис WAL (BATCH, 4.1): контрольна сума покриває його цілим, тож обрізаний збоєм пакет губиться весь, а пакет з цілими контрольними сумами, але неправильною структурою — `Corruption`. Записи пакета отримують послідовні номери послідовності й потрапляють в одну MemTable; рушій публікує номер останнього лише після всіх, тож `Get`, `Scan` та ітератори бачать пакет цілим або не бачать зовсім. Відновлення ріже таблиці лише між записами WAL. `WriteBatch::Put`/`Delete` відмовляють понад межі ключа, значення й `kMaxBatchSize` (256 МіБ) з `InvalidArgument` і нічого не змінюють; з `sync_wal` пакет — один `fsync`; порожній пакет нічого не пише (`EngineTest.TornBatchIsRecoveredWholeOrNotAtAll`, `BatchCutByAFullDiskIsLostWhole`, `SyncedBatchIsSyncedOnce`, `EngineConcurrencyTest.BatchIsSeenWholeOrNotAtAll`, `ReplayLogsTest.BatchIsNotSplitAcrossTables`, `WalBatchTest.MalformedBatchIsRejectedWithItsReason`, `WriteBatchTest.PutUpToExactlyTheBatchSizeLimitIsAccepted`; навантаження `EngineCrashTest`, `EngineFaultTest`, `lsm_crashtest` і фазери `wal_reader`, `recovery` містять пакети).
29. **Таблиці в об'єктному сховищі (`Options::object_store`, розширення; docs/OBJECT_STORE.md, розділ 5).** Кожна таблиця стає об'єктом `<object_prefix>sst/NNNNNN.sst`; WAL, MANIFEST, `CURRENT` і `LOCK` лишаються в каталозі. Рушій бачить усі файли через одне `Env`, і з об'єктним сховищем це `Env` таблиць (`src/db/table_store.h`): виклики на файлах таблиць воно перетворює на запити до сховища, решту передає `Env` опцій. Тому скидання, компакція й відновлення не змінилися: таблиця пишеться в `.tmp`, синхронізується й перевіряється локально, а перейменування в `.sst` вивантажує її в режимі `kIfAbsent` і видаляє локальну копію. Відкриття файлу таблиці не робить запиту; `GetFileSize` — `GetSize`; читання — запити діапазону через кеш блоків. `Open` перелічує префікс: знайдені номери вважаються зайнятими, а таблиці, яких немає в MANIFEST, видаляються, як і такі файли в каталозі. Щоб дві бази з одним префіксом не видаляли таблиці одна одної, нова база отримує випадковий 128-бітний id; MANIFEST записує його (тег 9, 9.3), а `<object_prefix>IDENTITY` — у сховищі. `Open` перевіряє `IDENTITY` до відкриття будь-якої таблиці: чужий id — `InvalidArgument`, відсутній `IDENTITY` бази з таблицями — `Corruption`; база без таблиць (зокрема та, чий перший `Open` не дописав `IDENTITY` або втратив відповідь) записує його. Базу не можна перенести між диском і сховищем: невідповідність опцій — `InvalidArgument`. Ітератори таблиць у сховищі читають наперед (`BufferedFile`: 16 КіБ, удвічі більше за кожне читання, що продовжує попереднє, до 1 МіБ), а фільтр і індекс таблиці читаються одним запитом, також для локальних таблиць (`TableStoreEnvTest.*`, `ClaimTest.*`, `BufferedFileTest.*`, `EngineObjectTest.TwoDatabasesCannotShareAPrefix`, `ObjectRequestTest.*`, `Answers/ObjectFaultTest.*`, `ObjectCrashTest.EveryCrashPointKeepsTheAcknowledgedWrites`; властивості рушія в половині прогонів, `lsm_crashtest --objects`).
30. **База без каталогу (порожній шлях з `Options::object_store`, розширення; docs/OBJECT_STORE.md, розділ 6).** Уся база — об'єкти під префіксом: `IDENTITY`, `sst/NNNNNN.sst`, `manifest/<20 цифр>` і `wal/<20 цифр>`; локальних файлів немає. Маніфест-об'єкт — журнал формату 4.1 з одним PUT, значення якого — повний знімок стану (`VersionEdit`) з двома новими полями (теги 10 і 11, 9.3); об'єкти пишуться один раз у режимі `kIfAbsent`. WAL-об'єкт — 52-байтовий заголовок (`LSMW`, версія формату 1, епоха, id записувача, CRC32) і журнал записів однієї групи. Запис додає свій запис WAL до відкритої групи в пам'яті; окремий потік завантажує групи по одній і по черзі: не частіше ніж раз на `wal_upload_interval_ms` (за замовчуванням 100 мс), а одразу — коли на групу чекає `Sync`, `Close` або запис із `sync_wal`. Без `sync_wal` запис повертається й видимий одразу, і падіння процесу губить незавантажені групи; із `sync_wal` запис повертається й стає видимим лише після завантаження своєї групи, а одночасні записи ділять одне завантаження. Перемикання MemTable запечатує групу: вона отримує номер і чекає в черзі, а записи нової MemTable йдуть у нову групу, тож скидання записує в маніфест початок WAL — перший номер наступної MemTable. Із `sync_wal` скидання чекає, доки завантажаться всі записи його MemTable: компакція лишає лише найновіший запис ключа, тож таблиця може містити тільки записи, які бачать читачі (цей дефект знайшли властивості рушія). `Open` перехоплює базу: читає найновіший маніфест n, пише n+1 з наступною епохою й новим id, програє гонку — починає знову (до 100 разів разом); після запису перелічує `manifest/` після n+1: новіший маніфест означає, що інший записувач тим часом перехопив базу й уже видалив свою заявку n+1, тож ця заявка — сміття, і `Open` теж починає знову; відтворює WAL-об'єкти від початку WAL (номери без пропусків; об'єкт пізнішої епохи — `Fenced`, своєї або спадної — `Corruption`) і пише на наступний номер *огорожу* — порожній WAL-об'єкт; якщо номер зайнятий, відтворює й той об'єкт і пробує наступний. Наприкінці, після маніфесту n+2, `Open` ще раз перелічує `manifest/`: новіший маніфест — `Fenced`. Попередній записувач дізнається про це на наступному завантаженні WAL (номер огорожі зайнятий — огорожі ніколи не видаляються) або маніфесту (номер зайнятий; а якщо новий записувач його вже видалив — після кожного скидання й компакції записувач перелічує `manifest/` після свого, і новіший маніфест означає `Fenced`). Новий код стану `Status::Fenced` (7) липкий. Попередній записувач нічого не видаляє з того, чим користується новий: компакція видаляє свої входи лише після переліку без новішого маніфесту; кожна епоха нумерує таблиці від (епоха − 1) · 2³²; `Open` видаляє таблиці, яких не називає стан, лише якщо новішого маніфесту немає. Видаляються: маніфести, коли той самий записувач записав новіший; WAL-об'єкти із записами, коли початок WAL їх минув; огорожі — ніколи (`DisklessTest.*`, `DisklessRaceTest.*` (гонки `Open` з іншим записувачем на кожному запиті, що має значення), `Answers/DisklessFaultTest.*`, `DisklessCrashTest.EveryCrashPointKeepsTheAcknowledgedWrites`, `ObjectLogTest.*`, `CreateObjectTest.*`, `VersionEditTest.KnownAnswerForTheWriterAndTheWalStart`; властивості рушія в третині прогонів, `lsm_crashtest --diskless`).
31. **Сховище в S3 (`NewS3ObjectStore`, розширення; docs/OBJECT_STORE.md, розділ 7).** Об'єкти лежать у кошику Amazon S3 або S3-сумісного сервісу. Ядро не має залежностей: SHA-256 і HMAC, підпис AWS Signature Version 4 (з хешем тіла; підписуються всі заголовки запиту) і невеликий XML-парсер відповідей (глибина до 32, без DOCTYPE). HTTP іде через інтерфейс `HttpClient` (`include/lsm/http.h`). Клієнт на libcurl збирається, якщо CMake знаходить libcurl (`LSM_WITH_CURL`: `AUTO`, `ON`, `OFF`); без нього бібліотека збирається, а `NewCurlHttpClient` повертає `NotSupported`. Об'єкт до `part_size` (16 МіБ) — один PUT, більший — multipart-завантаження: частина вивантажується, коли за нею є ще байти, тож об'єкт рівно в `part_size` лишається одним PUT; невдале або покинуте завантаження скасовується. `kIfAbsent` — заголовок `If-None-Match: *` на PUT або на завершенні multipart-завантаження; 412 — `AlreadyExists`. `GetRange` — GET з `Range` (0 байтів — HEAD, 416 — порожній результат), `List` — ListObjectsV2 з `encoding-type=url`, по 1000 ключів на сторінку. Відповідь 404 на читання — `NotFound` (крім `NoSuchBucket`), 501 — `NotSupported`, решта — `IOError` з методом, ключем, статусом, кодом і повідомленням S3. Відповідям сервісу сховище не довіряє: діапазон, довший за запитаний, перелік не за порядком або без просування, відсутній `Content-Length`, `UploadId` чи `ETag` — `IOError`. Запит повторюється до `max_attempts` (10) разів, якщо відповіді немає, на 408, 429, 5xx і на коди, які S3 просить повторити; пауза перед k-м повтором випадкова в [0, min(5 с, 50 мс · 2^k)], а `RequestTimeTooSkewed` виправляє годинник за `Date` відповіді. Повтор умовного запису, відповідь на який загубилася, отримує 412 на власний об'єкт. Тому на `AlreadyExists` рушій читає об'єкт і порівнює байти; для таблиць це додано в цій фазі (`TableStoreEnv::Upload`): без цього скидання падало, і дефект знайшов тест, що по черзі губить відповідь на кожен запит навантаження. Деякі S3-сумісні сервіси ігнорують `If-None-Match: *`, і тоді два записувачі бази без каталогу не огороджують один одного; `CheckConditionalWrites(store, key)` двічі пише один об'єкт і повертає `NotSupported`, якщо другий запис удався (`Sha256Test.*`, `HmacSha256Test.*` (RFC 4231), `SignatureV4Test.*` (приклади з документації S3), `UriEncodeTest.*`, `XmlTest.*`, `S3XmlTest.*`, `S3StoreTest.*`, `CheckConditionalWritesTest.*`, `CurlS3Test.*`, `CurlHttpClientTest.*`; контрактні тести сховища й `EngineS3Test.*` на трьох видах S3-сховища: фейковому сервісі в процесі (`tests/fake_s3.h` перевіряє підпис кожного запиту), тому самому через TCP з libcurl і справжньому сервісі, який називають змінні `LSM_TEST_S3_*`; `Faults/EngineS3FaultTest.*`; ціль фазингу `s3_xml`).
32. **Відкладене прибирання сміття (`Options::object_gc_delay_ms`, розширення; docs/OBJECT_STORE.md, 8.1).** Базу без каталогу можуть читати інші процеси (репліки, п. 33), тож записувач видаляє об'єкт лише через `object_gc_delay_ms` після того, як той став сміттям (за замовчуванням 60 000, до тижня; 0 — щойно його ніщо в процесі не читає). Сміття — таблиця, яку замінила компакція й не називає жодна контрольна точка; маніфест, коли той самий записувач записав новіший; WAL-об'єкти із записами, які минув початок WAL; огорожі — ніколи. Кожен маніфест містить список сміття (тег 12, 9.3): вид, діапазон номерів і мить, коли об'єкти стали сміттям, у мілісекундах годинника записувача; наступний записувач продовжує список, тож видаляє те, чого не встиг попередній, у записаний ним час. Видаляє окремий потік поза м'ютексом і спить до наступного терміну, не довше хвилини; `Close` теж видаляє те, чому настав час. Сміття, яке додав маніфест, чекає, доки записувач перелічить `manifest/` після нього й не знайде новішого (п. 30): до того базу міг перехопити інший записувач, і він цими об'єктами користується. Таблиця, яку ще читає цей процес (наприклад, ітератор), лишається до кінця читання — потік перевіряє знову кожні 100 мс; WAL-об'єкт, чиє завантаження ще йде, не видаляється, бо завантаження створило б його знову. Невдале видалення повторюється через секунду; запис, що називає об'єкт стану (рушій такого не пише), відкидається без видалення. Годинники записувачів, що змінюють один одного, мають збігатися з точністю, значно кращою за затримку. Сміття «з майбутнього» (годинник перевели назад, або в попереднього записувача він поспішав) рахується від миті, коли записувач його побачив, тож чекає не довше за затримку; спершу воно чекало, доки годинник наздожене, навіть із затримкою 0 (`DisklessTest.*Garbage*`, зокрема `GarbageFromTheFutureWaitsNoLongerThanTheDelay`, `…TableThatAReadUsesIsKeptUntilTheReadEnds`, `…FailedDeletionIsTriedAgain`, `VersionEditTest.*Garbage*`; властивості рушія видаляють одразу або через 1 чи 20 мс, `lsm_crashtest` — через секунду).
33. **Репліки лише для читання (`Options::read_only`, `replica_refresh_ms`, `Refresh()`, розширення; docs/OBJECT_STORE.md, 8.2).** Репліка нічого не перехоплює й не пише, тож їх може бути скільки завгодно поруч із записувачем. `Open` читає найновіший маніфест, відкриває його таблиці й будує MemTable з WAL-об'єктів від початку WAL. Кожні `replica_refresh_ms` (за замовчуванням 1000, до години; 0 — лише на `Refresh`) репліка перелічує `manifest/` після свого: якщо є новіший, переходить на найновіший — відкриває нові таблиці, лишає відкритими спільні й будує MemTable заново з WAL-об'єктів, які вже прочитала; потім читає WAL-об'єкти після останнього прочитаного. Номерів послідовності у WAL немає: запис отримує наступний номер після останнього запису свого маніфесту, як і в записувача. Новий останній номер репліка публікує лише разом зі станом, що його містить, тож читання ніколи не поєднує нову таблицю зі старим номером, для якого компакція могла не лишити версії ключа. Репліка бачить завантажені записувачем записи, із `sync_wal` — кожен запис, що повернувся; читання, що почалося після повернення `Refresh`, бачить усе, завантажене до його початку; ітератори зберігають свій стан. Репліка, що відстала, знаходить WAL-об'єкт або таблицю видаленими — тоді існує новіший маніфест, і вона переходить на нього; тому `object_gc_delay_ms` записувача має перевищувати інтервал оновлення й найдовше читання репліки. Після перехоплення репліка йде за новим записувачем; запис, `FlushMemTable` і `CompactAll` повертають `NotSupported`. WAL-об'єкт, видалений між переліком і читанням, репліка спершу повертала як `NotFound` замість переходу на новіший маніфест; дефект знайшов тест, що видаляє об'єкт саме в цю мить (`ReplicaTest.*`, зокрема `WalObjectDeletedBeforeItIsReadMeansANewerManifest` і `EveryFailedRequestOfACatchUpIsHarmless`).
34. **Контрольні точки (`CreateCheckpoint`, `DeleteCheckpoint`, `ListCheckpoints`, `Options::checkpoint`, розширення; docs/OBJECT_STORE.md, 8.3).** Контрольна точка — стан, що лишається: об'єкт `<prefix>checkpoint/<ім'я>`, маніфест-об'єкт, таблиці якого містять увесь стан, без WAL і без сміття. `CreateCheckpoint` спершу скидає MemTable, тож таблиці містять кожен запис, що повернувся до виклику; ім'я — від 1 до 128 літер, цифр, `.`, `_` і `-`, перший символ — літера чи цифра; зайняте ім'я — `AlreadyExists`. Записувач зберігає таблиці кожної відомої йому контрольної точки, навіть коли компакція зробила їх сміттям; після видалення точки їхня затримка починається знову, від видалення, бо репліка точки ще може їх читати. Про точки записувач дізнається переліком `checkpoint/`: на `Open`, коли видаляє точку сам і, поки знає хоч про одну, кожні `object_gc_delay_ms` (від секунди до хвилини); так він дізнається й про точку, видалену через репліку чи клоном (п. 35). Пошкоджена точка зупиняє `Open` з `Corruption` і своїм іменем; видалити її може репліка. Перехоплений записувач може записати точку вже після того, як новий записувач їх перелічив, і тоді таблиці точки ніхто не зберігає; тому після запису записувач перевіряє, що новішого маніфесту немає, а інакше видаляє точку й повертає `Fenced`. Власний маніфест, який фоновий потік записав під час цієї перевірки, не рахується: перевірка повторюється після нього. Спершу вона брала його за чужий, і справний записувач лишався `Fenced` (`CheckpointTest.FlushDuringTheCheckForANewerWriterDoesNotFence`, `TakeoverAfterAFlushDuringTheCheckIsFoundOut`). Запис, відповідь на який загубилася, читається назад; після невдалої спроби записувач тримає таблиці, доки спроба не вдасться, доки `DeleteCheckpoint` не видалить це ім'я або доки базу не відкриють знову: запис ще може дійти, тож перелік, у якому точки немає, нічого не міняє. Спершу такий перелік відпускав таблиці вже за секунду; це показав CI під Valgrind (`CheckpointTest.FailedAttemptOutlivesTheListingsUntilItIsDeleted`). Репліка точки читає незмінний стан: їй нічого наздоганяти, і потоку вона не запускає (`CheckpointTest.*`).
35. **Клони (`StorageEngine::CloneCheckpoint`, розширення; docs/OBJECT_STORE.md, 8.4).** Клон — нова база в тому самому сховищі, що починається зі стану контрольної точки іншої бази, джерела. Таблиць клон не копіює: він читає таблиці джерела там, де вони лежать, а свої пише під своїм префіксом. Його маніфест дає кожній таблиці точки власний номер від 2 і записує для неї *походження* й номер там (теги 13 і 14, 9.3); власні таблиці клона отримують наступні номери. Клон клону має таблиці кількох походжень: джерела й баз, з яких прийшли таблиці джерела. У кожному походженні таблиці клона тримає *якір* — контрольна точка `clone-<id клона>`: у джерелі це копія точки, у походженні джерела — копія якоря джерела там. Записувач походження дізнається про видалення лише переліком (п. 34), тож потім клон перевіряє, що кожен оригінал ще на місці й не змінився; інакше видаляє свої копії й повертає `InvalidArgument`. Наостанок перший маніфест клона, записаний у режимі `kIfAbsent`, створює клон і не вдається, якщо під префіксом уже є база. Проте база, створена під префіксом тим часом, могла вже видалити свій перший маніфест, тож потім клон читає найновіший маніфест після свого, якщо такий є: маніфест клона (його вже відкрив записувач) — гаразд, маніфест іншої бази — клон не вдається й видаляє свій маніфест і якорі; цей дефект знайшов тест, що відкриває іншу базу під префіксом посеред клонування. Таблицю походження, що стала сміттям, клон лише забуває; коли ні його стан, ні його точки не використовують таблиць походження, він видаляє свій якір там, і записувач походження видаляє ці таблиці після власної затримки. Контрольні точки, репліки й клони клону працюють як для будь-якої бази (`CloneTest.*` (зокрема `DatabaseThatTakesThePrefixFirstFailsTheClone` і `CloneOpenedRightAfterItsManifestSucceeds`), `VersionEditTest.KnownAnswerForOriginsAndExternalTables`, `OriginOrExternalTableOutOfRangeIsCorruption`).
36. **Компакція, що зважає на запити (розширення; docs/OBJECT_STORE.md, 8.5).** У сховищі переписування таблиці коштує читання й запису її цілої. Тому там компакція переносить таблицю Level 0 у Level 1 як є, без жодного запиту, якщо вона не перетинається з іншими таблицями Level 0, з таблицями Level 1 і з діапазоном, який покриває злиття решти входів. Маніфест записує перенесення як видалення й додавання тієї самої таблиці, і сміттям вона не стає. Перенесення рахує `EngineStats::compaction_tables_moved`, `lsm_cli stats` їх друкує (`CompactionTest.TablesThatOverlapNothingMove`, `…TablesThatOverlapOrLieInTheMergeAreMerged`, `DisklessTest.CompactionMovesTablesThatOverlapNothing`).
37. **Кеш на диску (`NewCachedObjectStore`, `include/lsm/cached_object_store.h`, розширення; docs/OBJECT_STORE.md, 8.6).** Обгортка будь-якого сховища, що тримає шматки об'єктів (`chunk_size`, за замовчуванням 1 МіБ) файлами на локальному диску: байти шматка і їхній CRC-32. Читання розширюється до цілих шматків; шматки з диска читаються там, кожна послідовність відсутніх — один запит діапазону, і її шматки зберігаються. Шматок, що не прочитався цілим, запитується знову. Коли читання дійшло до кінця об'єкта, кеш знає його розмір і сам відповідає на `GetSize`. Записи йдуть у сховище; успішний запис зберігає новий об'єкт (`cache_writes`), тож компакція читає з диска те, що записало скидання. Не більше `capacity` байтів шматків; першими йдуть найдавніше використані, а файл, який ще читають, — коли читання закінчиться. Запис або видалення через кеш відкидає шматки свого ключа; читання, що йшло під час запису чи видалення свого ключа, може мати байти двох версій, тож його результат відкидається й діапазон читається зі сховища одним запитом. Так кеш виконує контракт сховища, і контрактні тести проходять і на ньому. Кешувати можна лише ключі, які ніхто інший не змінює: за замовчуванням це таблиці, бо таблиця пишеться один раз під номером, що більше не використовується. Кеш починає порожнім: відкриваючись, видаляє шматки, що лишилися в каталозі, а знищуючись — свої, бо кеш, збережений між перезапусками, не знав би, чи не замінив тим часом ключ інший процес; одним каталогом користується один кеш (файл блокування). Диск, що відмовив або заповнився, лише зменшує те, що кеш тримає (`DiskCacheStats::disk_errors`). Тест падіння процесу бази без каталогу (п. 30) рахував запис підтвердженим, якщо той повернувся до кінця копіювання об'єктів, а не до падіння; запис, що повернувся під час копіювання, рахувався, хоча його WAL-об'єкта в копії не було, і під навантаженням тест падав, хоча рушій був правий; тепер падіння позначається до копіювання (`DiskCacheTest.*`, `DiskCacheRaceTest.*`, `DiskCacheFileTest.*`, контрактні тести на сховищі `cached`).

### 9.3. Бінарні формати

Формати WAL (4.1) і SSTable (4.3) наведено вище; далі — деталі, яких там немає.

- **Внутрішній ключ.** MemTable і SSTable зберігають `user_key | fixed64(seq << 8 | type)`, де `type` збігається з байтом типу WAL (`0x01` PUT, `0x02` DELETE). Порядок: user key за зростанням, потім sequence за спаданням — найновіша версія першою. Номери послідовності — від 1 до 2⁵⁶ − 1. Bloom filter будується за user key.
- **Data Block.** Запис: `varint32 shared | varint32 non_shared | varint32 value_len | key_delta | value`; restart interval за замовчуванням 16 (`Options::block_restart_interval`); блок закінчується масивом `fixed32` restart-зміщень і їх кількістю. Читач перевіряє, що перше зміщення — 0, зміщення строго зростають і кожне вказує на початок запису з `shared == 0`.
- **Index Block.** Ключ запису — найбільший ключ data-блоку; значення — `varint64 offset | varint64 size`. Restart interval індексу = 1.
- **Bloom filter.** Бітовий масив (мінімум 64 біти) + 1 байт *k*; *k* = round(bits_per_key · ln 2), обмежено [1, 30]. Невідоме *k* трактується як «можливо присутній». Фільтр є лише тоді, коли рівні за компаратором ключі мають однакові байти (9.2, п. 24).
- **MANIFEST і CURRENT.** MANIFEST має формат WAL (4.1) з більшою межею значення — 2³² − 1 байтів — і без записів BATCH; кожен запис — PUT з порожнім ключем, значення якого — закодований `VersionEdit`: послідовність полів «тег `varint32` + значення»: 1 — ім'я компаратора, 2 — `log_number`, 3 — наступний номер файлу, 4 — `last_sequence`, 5 — видалений файл (рівень і номер), 6 — новий файл (рівень, номер, розмір, кількість записів, найменший і найбільший ключ), 7 — новий журнал (номер), 8 — закритий журнал (номер і остаточний розмір у байтах), 9 — id бази, таблиці якої в об'єктному сховищі (непорожній рядок; є в кожному знімку такої бази, 9.2, п. 29), 10 — записувач бази без каталогу (`varint64` епоха ≥ 1, потім id з префіксом довжини, непорожній), 11 — початок WAL такої бази (`varint64` ≥ 1: перший WAL-об'єкт, записів якого ще немає в таблицях); маніфест бази без каталогу має обидва, а `log_number` у нього 0 (9.2, п. 30), 12 — сміття (`varint32` вид: 1 — таблиця, 2 — маніфест, 3 — WAL-об'єкти; `varint64` перший і останній номер, для таблиці й маніфесту однакові; `varint64` мить у мілісекундах, 9.2, п. 32), 13 — походження таблиць клона (`varint32` id ≥ 1, префікс і непорожнє ім'я якоря з префіксами довжини), 14 — таблиця походження (`varint64` номер у клоні, `varint32` id походження, `varint64` номер у походженні); 13 і 14 — 9.2, п. 35. `Corruption`: невідомий тег, обрізане поле, рівень поза [0, 2), номер файлу понад 2⁶⁰, номер послідовності понад 2⁵⁶ − 1, ключ без тегу. Поле, якого в записі немає, зберігає значення з попередніх записів; якщо жоден запис MANIFEST не містить `log_number`, наступного номера файлу або `last_sequence`, це `Corruption` (`VersionSetTest.ManifestThatLacksACounterIsCorruption`, `LaterEditWithoutCountersKeepsTheirValues`). Кожен `Open` пише новий MANIFEST зі знімком стану; `CURRENT` містить `MANIFEST-NNNNNN\n` і замінюється атомарно.
- **Імена файлів:** `NNNNNN.log` (WAL), `NNNNNN.sst` (таблиця), `NNNNNN.tmp` (файл до публікації), `MANIFEST-NNNNNN`, `CURRENT`, `LOCK`. `NNNNNN` — номер файлу від 1, щонайменше шість цифр; нулі попереду — лише до шести цифр. Файл з іншим іменем рушієві не належить (9.2, п. 20).

### 9.4. Відповідність тестів каталогу 6.2

| ID | Тест(и) | Що перевірено менше, ніж у каталозі |
|---|---|---|
| U-01 | `SkipListTest.InsertAndLookup100kRandomKeys`, `SeekFindsFirstGreaterOrEqual`, `BackwardIteration`, `HeightDistributionIsGeometric`, `MaxHeightGrowsLogarithmically` | SkipList не має операції видалення (видалення — це tombstone у MemTable, `MemTableTest.*`) |
| U-02 | `BloomFilterTest.NoFalseNegativesAndLowFalsePositiveRate` (≤ 1.2 % для 1 000…100 000 ключів), `FilterBitsKnownAnswer`, `ParametersFollowTheFormulas`, `BloomProperty.NoFalseNegatives`, `FilterBlockBuilderTest.*` | — |
| U-03 | `LRUCacheTest.EvictsLeastRecentlyUsed`, `LookupRefreshesRecency`, `EvictionIsByCharge`, `UsageNeverExceedsCapacityAfterAnyInsert`, `LRUCacheProperty.BoundedUsageAndRecentEntryPresent` | — |
| U-04 | `TableTest.MagicNumberKnownAnswer`, `FooterFieldsKnownAnswer`, `FirstDataBlockKnownAnswer`, `BlockTest.LayoutKnownAnswer`, `RestartEntryStoresFullKeyKnownAnswer`, `TableTest.RoundTripAcrossManyBlocks`, `TableProperty.BuildReadRoundTrip` | — |
| U-05 | `WalTest.RecordLayoutKnownAnswer`, `ChangedByteAnywhereInMiddleRecordIsCorruption`, `DamagedLengthBeforeIntactRecordIsCorruption`, `WalFieldTest.*` (пошкоджене поле з перерахованими CRC), `Crc32Test.*` | — |
| P-01 | `BlockProperty.P01_EncodeDecodeRoundTrip`, `P01_ArbitraryKeysRoundTrip`, `TableProperty.RestartIntervalOnRawBlocks` | — |
| P-02 | `EngineProperty.P02_ReadAfterDeleteWithConcurrentThreads` (весь рушій, публічний API, паралельні письменники, читачі й компакції), `EngineProperty.AnySequenceOfCallsMatchesTheModel`, `MemTableProperty.LookupReturnsTheLastOperation` | — |
| P-03 | `EngineProperty.P03_StrictlyIncreasingKeysWithConcurrentThreads` (весь рушій, `Scan` і `NewIterator` під час записів і компакцій), `IteratorProperty.StrictlyIncreasingKeysInMemTableAndTable`, `EngineScanTest.*` | — |
| P-04 | `EngineProperty.P04_ScanIsTheSameAfterCompaction`, `CompactionTest.MergesLevelsKeepingTheNewestValues` | — |
| D-01 | `EngineModelTest.D01_MatchesStdMapAfterEveryOperation`: 50 000 операцій (Put, Delete, Get, Scan) з flush, компакціями й перевідкриттями посередині; ключі всіх форм (порожній, спільні префікси, байти `0x00` і `0xFF`, довжини 127–130 і 300), порядок ітератора звіряється як список. Той самий прогін зі зворотним порядком (`MatchesStdMapInReverseOrder`) і з порядком без урахування регістру (`MatchesStdMapWhenEqualKeysDifferInBytes`). `MemTableTest.RandomOperationsMatchVersionModelAfterEveryOp`; на реальному диску й довільно довго — `tools/lsm_soak` (`tools_soak_smoke`) | після кожної операції звіряються її ключ, один випадковий ключ і діапазон до 7 ключів; увесь стан — кожні 1 000 операцій |
| D-02 | `RocksDbTest.D02_ScansAtTheEdges` (усі пари з 27 меж: порожній діапазон, поза ключами, спільні префікси, видалені й перезаписані ключі на межі; у MemTable, L0 і L1), `D02_SeeksStayInsideTheRange`, `D02_RandomHistory` (20 000 операцій, flush, компакції, перевідкриття, закріплені ітератори). Збирається з `-DLSM_WITH_ROCKSDB=ON`, у CI — job `linux-gcc-release`. Ті самі межі проти `std::map` — `EngineScanTest.*`, завжди | — |
| F-01 | цілі фазингу `block` і `table` (libFuzzer і `fuzz_*_smoke` у ctest); `TableTest.RandomDamageIsCorruptionOrExactPrefix`, `BlockTest.RandomDamageNeverCrashesAndOnlyReportsCorruption`, `CraftedBlockTest.*`, `BlockCreateTest.*`, `TableTest.*IsCorruption` | неправильний порядок ключів і змінений фільтр із перерахованим CRC не виявляються (9.2, п. 27) |
| F-02 | цілі фазингу `wal_reader` і `recovery`; їхній оракул — окремий декодер формату 4.1 (`fuzz/wal_model.h`) із власною CRC, а не читач рушія; `WalRandomDamageTest.*`, `WalProperty.ChangedByteGivesPrefixAndCorruption`, `CutGivesCompletePrefix` | — |
| (MANIFEST) | ціль фазингу `version_edit`; `VersionEditTest.EveryPrefixIsCorruptionOrAShorterEdit`, `VersionSetTest.EveryChangedByteOfTheManifestIsDetected`, `EngineFilesTest.*` (кожен файл бази по черзі: видалено, обрізано, змінено байт, підмінено іншим) | (поза каталогом) |
| FI-01 | `WalTest.CutInsideLastRecordIsTornTail`, `WalProperty.CutGivesCompletePrefix`, `EngineTest.TornWalTailIsRecoveredAndLaterWritesSurvive`, `EngineCrashTest.*` (відключення живлення в кожній точці); на реальній ФС — `tools/lsm_crashtest`: процес-письменник знищується (`TerminateProcess`/`SIGKILL`) у випадковий момент, після чого перевіряються всі підтверджені записи (`tools_crash_loop_smoke`); на Linux також `SyscallSweepTest.ProcessThatEndsAtAnyCallKeepsTheAcknowledgedWrites`: процес знищується перед кожним системним викликом навантаження по черзі | — |
| FI-02 | `BuilderTest.DiskFullReportsErrorAndKeepsData`, `EveryFailedCallLeavesNoFileAndRetrySucceeds`, `EngineFaultTest.*` (збій кожного виклику ФС будь-якого типу під час роботи й під час відновлення), `CompactionTest.EveryFailedCallLeavesNoOutput`. Перехоплення системних викликів Linux на реальній ФС (`tests/syscall_test.cc`): `SyscallSweepTest.EveryFailedCallKeepsTheAcknowledgedWrites` (збій кожного виклику по черзі), `SyscallTest.EveryErrorIsReportedWithItsReason` (кожен виклик, який робить кожна операція `Env`), `ShortReadsAreContinued` | — |
| M-01…M-04 | Mull у CI (jobs `mutation-<модуль>`), результати в 9.5, розбір мутантів, що вижили, — у 9.9 | — |
| S-01, S-03 | увесь набір під `-DLSM_SANITIZE=address,undefined`; усі тестові програми під Valgrind (memcheck) — `scripts/valgrind.sh`, у CI — job `valgrind` | під Valgrind, який сповільнює код у 20–50 разів, властивості RapidCheck перевіряють по 10 випадків, а цілі фазингу — зерна і 200 мутацій |
| S-02 | `EngineConcurrencyTest.S02_SixteenThreadsMixed` під TSan: 16 потоків (6 письменників Put/Delete, 7 читачів Get, 2 потоки Scan, 1 потік flush і компакцій) зі стартовим бар'єром; `NotFound` дозволено лише для ключів, які письменник справді видаляє. `KeyThatIsNeverDeletedIsAlwaysFound` (один ключ перезаписується під час компакцій; `NotFound` — помилка), `EngineTest.TwoThreadsWriteTheSameKeys`, `CloseWhileOtherThreadsUseTheEngine`; також `LockFreeSharedPtrTest.ManyReadersOneWriter`, `FileCacheTest.ConcurrentReadersStayUnderTheLimit`, `SkipListTest.ConcurrentReadersWithSingleWriter`, `LRUCacheTest.ShardedCacheUnderConcurrentAccess`, `TableTest.ConcurrentReadersWithSmallCacheSeeCorrectValues` | — |
| B-01…B-03 | `bench/lsm_bench` (9.6) | власна програма замість Google Benchmark (9.7) |

### 9.5. Гейти якості: результати

| Гейт | Вимога | Результат | Як виміряно |
|---|---|---|---|
| G-01 | гілки ≥ 90 %, рядки ≥ 92 % | **98.0 % гілок** (1 692 з 1 726), **97.3 % рядків** (4 636 з 4 763) ядра (`src/`) | clang 14, source-based coverage, `llvm-cov`; усі програми, які запускає ctest; `scripts/coverage.sh` (CI job `coverage` падає нижче гейта) |
| G-02 | Mull ≥ 80 % (`sstable/`, `memtable/`, `wal/` ≥ 85 %); кожен мутант, що вижив, вбито або описано | **93.3 %** (1 345 з 1 442 мутантів); `sstable/` 93.4 %, `memtable/` 91.8 %, `wal/` 98.7 %; також `compaction/` 88.2 % (метадані документа вимагають ≥ 85 % і для нього) — **виконано**: кожен із 97 мутантів, що вижили, описано в 9.9 | Mull 0.34.2, clang 15, Ubuntu 22.04, локально (WSL) з тією самою конфігурацією, що й CI jobs `mutation-<модуль>`: мутанти лише з модуля, для кожного — юніт-тести модуля; job падає нижче свого порога |
| G-03 | 0 попереджень ASan, UBSan, TSan, Valgrind | ASan+UBSan: 618 з 618; TSan: 618 з 618; Valgrind: 0 помилок і 0 витоків у всіх тестових програмах і цілях фазингу | clang 14, Ubuntu 22.04 (WSL), `setarch -R`; Valgrind (memcheck) — `scripts/valgrind.sh` на збірці Debug GCC 11, властивості RapidCheck — по 10 випадків; ті самі перевірки — у jobs CI |
| G-04 | ≥ 1 год libFuzzer без падінь | 0 падінь і 0 порушень оракулів за 5 × 1 год | libFuzzer (clang 14), ASan+UBSan, від корпусу зерен кожної цілі; виконань: `table` 143.3 млн, `version_edit` 129.9 млн, `block` 73.0 млн, `wal_reader` 21.0 млн, `recovery` 6.4 млн. Після цього прогону ядро змінено лише в дрібницях: межа `max_open_files`, закриття невдалого MANIFEST перед видаленням (9.8, дефект 26), дві зайві перевірки в `block.cc` і `skiplist.h` |
| M4 | ядро ≥ 3 500 рядків | 6 691 | 9.1 |

Примітка до G-01. `gcov`/`lcov` (GCC 11) на наборі тестів до розбору мутантів (9.9) показував 96.9 % рядків і лише 67.8 % гілок: GCC рахує гілки вбудованого коду стандартної бібліотеки та шляхи винятків, яких у вихідному коді немає. Гейт, як і передбачає розділ 7, рахує `llvm-cov` за гілками вихідного коду.

Примітка до G-02. Mull запускає тестову програму один раз на кожного мутанта, тож кожен модуль перевіряє окремий job лише юніт-тестами цього модуля (без повільних циклів `EngineCrashTest`, `EngineFaultTest`, D-01 і `EngineStdEnvTest`); мутант, якого вбиває лише тест іншого модуля, тут лічиться як живий. Мутант із тайм-аутом лічиться вбитим, як і у звіті Mull.

| Модуль | Мутантів | Вбито | Вижило | Mutation score |
|---|---|---|---|---|
| `src/db/` | 377 | 343 | 34 | 91.0 % |
| `src/sstable/` | 316 | 295 | 21 | 93.4 % |
| `src/util/` | 183 | 179 | 4 | 97.8 % |
| `src/env/` | 167 | 152 | 15 | 91.0 % |
| `src/memtable/` | 98 | 90 | 8 | 91.8 % |
| `src/wal/` | 78 | 77 | 1 | 98.7 % |
| `src/filter/` | 73 | 71 | 2 | 97.3 % |
| `src/cache/` | 53 | 49 | 4 | 92.5 % |
| `src/compaction/` | 51 | 45 | 6 | 88.2 % |
| `src/format/` | 46 | 44 | 2 | 95.7 % |
| **Разом** | **1 442** | **1 345** | **97** | **93.3 %** |

Інструментовано всі програми, а не лише бібліотеку: inline-функції та шаблони із заголовків ядра компілюються і в тестові програми, а лінкер лишає одну копію, тож інакше тести могли виконувати немутовану копію (так було в першому вимірюванні: `memtable/` 57.7 %, `util/` 76.5 %). Розбір кожного мутанта, що вижив, — у 9.9.

Новіша версія Mull 0.39.1 (clang 18, Ubuntu 24.04) з тими самими налаштуваннями дає 93.2 % (1 962 мутанти, вижило 134), і кожен модуль також проходить свій поріг; `compaction/` — 87.9 %. Рецензент тією самою версією на коміті `33f8965` отримав 90.2 % (1 833 мутанти), а для `compaction/` — 79.2 %.

### 9.6. Бенчмарки B-01…B-03

`build/bench/lsm_bench` з параметрами за замовчуванням: 200 000 ключів по 15 байтів, значення по 100 байтів, 100 000 випадкових `Get`; опції рушія за замовчуванням (MemTable 4 МБ, блок 4 КБ, кеш 32 МБ, 10 бітів фільтра на ключ, без `fsync` на кожен запис). Збірка Release, MinGW GCC 16, Windows 11, AMD Ryzen 5 6600H, SSD. B-01 на диску — медіана 17 прогонів; решта чисел — з одного прогону. «Холодний» кеш — щойно відкритий рушій з порожнім кешем блоків; кеш сторінок ОС не скидається.

| ID | Вимірювання | На диску (NTFS) | У пам'яті (`--mem`) |
|---|---|---|---|
| B-01 | послідовні `Put` | **210 055 оп/с** (24.2 МБ/с) | 916 725 оп/с (105.4 МБ/с) |
| B-02 | `Get`, холодний кеш: p50 / p99 / p99.9 | 1.7 / 13.5 / 43.8 мкс | 1.5 / 5.9 / 40.0 мкс |
| B-02 | `Get`, гарячий кеш: p50 / p99 / p99.9 | 1.5 / 3.1 / 6.2 мкс | 1.5 / 3.3 / 6.4 мкс |
| B-03 | `Get` без фонової роботи: p50 / p99 / p99.9 | 2.9 / 5.2 / 9.2 мкс | 1.8 / 4.1 / 7.4 мкс |
| B-03 | `Get` під час компакції: p50 / p99 / p99.9 | 2.6 / 5.4 / 16.7 мкс | 1.9 / 4.9 / 8.1 мкс |
| B-03 | тривалість компакції (L0 з 4 файлів + увесь L1) | 0.40 с | 0.12 с |

Медіана B-01 перевищує ціль ≥ 150 000 оп/с. Розкид між прогонами на ноутбуці великий: від 128 294 до 221 319 оп/с, і 3 із 17 прогонів були нижче цілі. Попередня версія коду, запущена по черзі з новою, дає такий самий розкид (від 97 973 до 223 096 оп/с), тож він походить від машини, а не від змін. У B-03 обидва вимірювання починаються з однаково прогрітого кешу; під час компакції на диску p99 зростає приблизно на 4 %, p99.9 — приблизно в 1.8 раза (читання конкурують із компакцією за диск і процесор і зустрічають ще не кешовані блоки нових таблиць). Бенчмарк запускається також у CI (job `linux-gcc-release`), але числа віртуальних машин GitHub між собою не порівнювані, тому регресії він не відстежує.

### 9.7. Відхилення від плану

- **L8: власна програма замість Google Benchmark.** Для p50/p99 потрібні затримки окремих операцій, тому `bench/lsm_bench` міряє кожну операцію сам. B-01 пише окремими `Put`: пакетів записів (write batch) в API немає.
- **L5: відключення живлення змодельовано,** а не відтворено: `PowerCutEnv` втрачає несинхронізовані дані повністю, обрізає їх або лишає на їхньому місці нулі. Збої викликів перевіряються на обох рівнях, які називає план: в `Env` (`FaultInjectionEnv`) і в системних викликах Linux (`lsm_syscall_tests`). Справжнє відключення живлення — лише вручну, у віртуальній машині (README, «Testing in a real environment»).
- **Mull (G-02):** мутантів кожного модуля перевіряють лише його юніт-тести (9.5). Мутанти, що відрізняються тільки на Windows або яких вбиває лише програма з перехопленням системних викликів, описано в 9.9.
- **Один фоновий потік** виконує і flush, і компакцію (2.3); план передбачав два.

### 9.8. Виправлені дефекти

**Під час M3–M5.** Окрім трьох дефектів із рецензії проміжного етапу (заголовок WAL з CRC, спільні межі розмірів, ємність шардованого кешу), виправлено:

1. **Restart-зміщення всередині останнього запису блоку** приймалося; `Seek` через нього декодував запис із середини. Знайшла ціль фазингу `block`; тепер це `Corruption` (`CraftedBlockTest.RestartInsideTheLastEntryIsCorruptionOnScan`, `…OnSeek`).
2. **`CompactAll` міг повернутися раніше, ніж відбулася запитана ним компакція,** бо запити ділили один прапорець; тепер кожен запит має номер (ticket).
3. **Після невдалого оновлення `CURRENT` новий MANIFEST видалявся,** хоча `CURRENT` уже міг його називати; тепер він лишається.
4. **Відновлення видаляло щойно записані таблиці, коли `LogAndApply` повертав помилку,** хоча зміна могла вже бути довговічною; наступний `Open` падав з «missing table file». Знайшов `EngineFaultTest.EveryFailedCallDuringRecoveryIsHarmless`.
5. **`RenameFile` у каталог, якого немає, на Windows давав `IOError` замість `NotFound`:** libstdc++ (GCC 15) повертає кожну невдачу `rename` як `EIO`. Знайшла властивість `EnvProperty.MemEnvBehavesLikeTheFileSystem` у CI (MinGW GCC 15; з GCC 16 дефект не відтворюється). Тепер реальна ФС, як і MemEnv, перевіряє каталог цілі.

**Під час першого розбору мутантів** — три розбіжності двох реалізацій `Env`:

6. **`MemEnv::RenameFile` поверх каталогу виконувався успішно,** а реальна ФС дає помилку; тепер обидві повертають `IOError`.
7. **`MemEnv::CreateDir` під файлом повертав помилку, але лишав уже створені проміжні каталоги;** тепер він спершу перевіряє весь шлях і нічого не створює (`CreateDirUnderAFileFailsAndCreatesNothing`).
8. **`SyncDir("")` на Windows давав `NotFound`,** а на POSIX синхронізував поточний каталог; тепер `""` — поточний каталог на обох (`EnvContractTest.EmptyNameIsTheCurrentDirectory`).

**За рецензією передфінальної версії:**

9. **Живий ключ міг вважатися відсутнім.** Читач брав номер послідовності раніше, ніж закріплював файли. Якщо між цими кроками ключ перезаписали й пройшла компакція, у таблицях лишалися тільки версії, новіші за номер читача, і `Get` повертав `NotFound`, а `Scan` пропускав ключ. Тепер порядок зворотний (9.2, п. 14). Тест, який це знаходить: `EngineConcurrencyTest.KeyThatIsNeverDeletedIsAlwaysFound`.
10. **Чужий файл з іменем на зразок `9.log` зупиняв `Open`,** а чужий `5.tmp` видалявся; тепер рушієві належать лише імена, які він пише (9.2, п. 20).
11. **`bloom_bits_per_key` не мав верхньої межі,** і величезне значення завершувало процес через `std::bad_alloc` у фоновому потоці; тепер межа — 64.
12. **Кожна таблиця тримала свій файл відкритим,** тож велика база вичерпувала ліміт процесу; тепер є `max_open_files` (9.2, п. 22). Про саму межу — ще дефект 25.
13. **`CheckInvariants` працював після `Close`** усупереч документації (9.2, п. 15).
14. **З компаратором, для якого різні байти рівні, `Get` після flush не знаходив ключ в іншому написанні,** бо фільтр хешує байти (9.2, п. 24).
15. **Втрата записів, про яку `Open` мовчав:** зник або обрізаний старіший WAL, зник `CURRENT` (база відкривалася порожньою, а її таблиці видалялися). Тепер це `Corruption` (9.2, п. 5, 20, 21).
16. **Сканування відкривало й читало кожну таблицю L1,** навіть якщо діапазон — один ключ (9.2, п. 23).
17. **`MemEnv` і реальна ФС повертали різні коди помилок** для шляху не того виду; тепер обидві виконують таблицю контракту (9.2, п. 17).

**Під час власної перевірки перед здачею:**

18. **Порожня MemTable вважалася повною, якщо `write_buffer_size` ≤ 4 КіБ.** Розмір рахували за виділеною пам'яттю, а арена одразу виділяє блок 4 КіБ, тож кожен `Put` замінював MemTable, а потім чекав на компакцію. Тепер рахуються зайняті байти (9.2, п. 26).
19. **MANIFEST, обрізаний рівно на межі запису, відкривався без помилки,** а таблиці з утрачених записів видалялися. Виявив `EngineFilesTest.FileCutAtAnyLength`; тепер про це свідчить непорожній журнал, якого MANIFEST не називає (9.2, п. 21).
20. **Журнал із самих нульових байтів давав `Corruption`** («bad magic»), хоча такий файл лишає відключення живлення до запису перших блоків; база після збою не відкривалася. Знайшов новий режим `PowerCutEnv`; тепер це обірваний запис (`WalTest.LogOfZerosIsTornTail`).
21. **`VerifyTableFile` не перевіряла порядку ключів,** хоча її опис це обіцяв (`VerifyTableFileTest.KeysOutOfOrderAreCorruption`).
22. **На Windows шлях із не-ASCII символами передавався в `fopen` у кодуванні системи,** а не в UTF-8 (`EnvContractTest.NamesOutsideAsciiSurvive`); крім того, дочірні процеси успадковували відкриті файли бази (`StdEnvTest.ChildProcessesInheritNoFile`).
23. **`put k` без значення в інтерактивному `lsm_cli` зберігав порожнє значення** і друкував `OK`; тепер друкується підказка, а порожнє значення записує `put k` з пробілом наприкінці (`tools_cli`).
24. **Запис MANIFEST мав ту саму межу, що й значення користувача, — 64 МіБ.** Зміна, яка описує понад 511 таблиць із ключами по 64 КіБ, не записувалася: `CompactAll` повертав помилку, а база, яка назбирала стільки таблиць кількома змінами, більше не відкривалася б (`ManifestSizeTest.RecordMayBeLargerThanTheLargestValue`).
25. **Стандартне `max_open_files` (256) не зважало на ліміт процесу.** Якщо `ulimit -n` був меншим, база з багатьма таблицями не відкривалася: «Too many open files». Це показав тест із рецензії (H7), запущений без змін. Тепер рушій питає систему про межу (9.2, п. 22).
26. **Після невдалого запису першого MANIFEST файл лишався в каталозі на Windows:** `CreateNew` видаляв його, не закривши. Знайшло нове правило `FaultInjectionEnv` — відкритий файл не можна ні видалити, ні перейменувати (`VersionSetTest.ManifestThatCannotBeWrittenIsRemoved`).

### 9.9. Розбір мутантів, що вижили (G-02)

Тут описано кожного мутанта, який вижив в останньому прогоні Mull 0.34.2 (9.5), — 97. Позиції — рядок:стовпець у поточному коді. Там, де висновок не видно із самого рядка, ту саму зміну внесено вручну в копію коду, і на ній запущено весь набір тестів. Прогалин у тестах серед них немає: поведінка або не змінюється, або змінюється лише на вході, недосяжному на практиці, або (два мутанти) її перевіряє окрема програма `lsm_syscall_tests`.

| Висновок | Мутантів |
|---|---|
| артефакт Mull: мутант прибрав не той виклик, який видно в рядку | 44 |
| еквівалентний: на межі обидві гілки дають те саме | 21 |
| еквівалентний: зайве скидання | 7 |
| змінюється лише ємність буфера, момент звільнення пам'яті або швидкість | 8 |
| той самий код помилки, інший текст повідомлення | 7 |
| вхід, недосяжний на практиці | 8 |
| вбиває лише `lsm_syscall_tests` | 2 |
| **Разом** | **97** |

**Артефакти Mull (44).** Мутатор `cxx_remove_void_call` прибирає виклик без результату, а звіт показує весь оператор. У цих рядках такий виклик — деструктор тимчасового об'єкта (`Status`, `std::string`, `unique_ptr` після `std::move`) або порожня функція `IgnoreError()`, а не те, що оператор робить. Сам виклик (`RemoveFile`, `push_back`, `AddFile`, `Insert`, `Fail` та інші) прибрано вручну на кожній позиції, і щоразу хоча б один тест падає. Позиції:

- `compaction.cc` 135:5, 137:3, 190:7;
- `lru_cache.cc` 150:5, 166:3;
- `arena.cc` 58:3;
- `env.cc` 43:5; `env_std.cc` 371:7; `mem_env.cc` 186:9;
- `block.cc` 40:3; `table.cc` 77:3, 144:3, 275:9, 280:11; `table_block_cache.h` 42:5;
- `builder.cc` 38:5, 47:5, 48:5;
- `db_impl.cc` 99:21, 226:7, 236:5, 245:3, 291:7, 391:5, 433:3, 469:3, 518:3, 520:5, 527:7, 531:3, 607:7, 661:7;
- `db_iter.cc` 46:5; `recovery.cc` 184:7;
- `version_set.cc` 62:3, 69:5, 206:5, 236:5, 434:7, 449:5.

Ще три мутанти прибирають єдиний виклик у тілі деструктора: `file_cache.cc` 12:36, `lru_cache.cc` 34:14, `mem_env.cc` 342:37. Компілятор створює кілька копій деструктора, і Mull змінює не ту, яку викликає програма; ту саму зміну, внесену вручну, вбивають `FileCacheTest.DestroyedFileIsClosedAndFreesItsPlace`, `LRUCacheTest.DestroyedCacheReleasesItsValues` і `EnvContractTest.ReleasedLockCanBeTakenAgain`. Останній — `dbformat.cc` 51:3, де прибрано `std::abort()`: після цього виконання провалюється в наступну функцію в пам'яті, а нею виявився сусідній мутант, який сам викликає `abort` (видно в дизасемблері). Заміну `abort` на `exit` вбиває `InternalKeyDeathTest.KeyWithoutATagStopsTheProcess`.

**Межа, на якій обидві гілки дають те саме (21).**

- `compaction.cc` 25:57, 28:55: при рівних ключах присвоюється те саме.
- `merging_iterator.cc` 56:36: дочірній ітератор ніколи не порівнюється сам із собою.
- `memtable.cc` 68:12, 75:14: `memcpy` нуля байтів.
- `skiplist.h` 250:14: висота дорівнює поточній, цикл порожній.
- `log_reader.cc` 31:22, `env_std.cc` 210:17: зайве читання нульової довжини одразу завершує цикл.
- `env_std.cc` 146:11: після повного читання прапорця помилки немає.
- `env_std.cc` 365:53: після помилки ітератор каталогу дорівнює кінцевому, тож цикл однаково завершується.
- `crc32.cc` 37:12: останні 4 байти обробляє побайтовий цикл, CRC той самий.
- `mem_env.cc` 24:14, 29:11: копіюється 0 байтів; 118:16: остання частина шляху порожня і пропускається.
- `block.cc` 135:49: ключі блоку різні, тож знаходиться той самий запис; 216:26: рівність обробляє попередня умова.
- `builder.cc` 89:13: перевіряються лише таблиці, у яких є хоча б один запис.
- `db_impl.cc` 628:46: `force` важить, лише коли в L0 менше `level0_compaction_trigger` файлів, а без ручного запиту компакція тоді не запускається.
- `db_iter.cc` 43:51: `target` дорівнює нижній межі, присвоюється те саме значення.
- `version_set.cc` 23:48: кеш ємністю 0 нічого не зберігає, як і відсутній кеш.
- `version_set.cc` 382:76: найменші ключі файлів L1 різні.

**Зайве скидання (7).** `block.cc` 160:10, 173:10, 195:7: ключ і стан ітератора скидає також наступний крок. `table.cc` 256:16, 282:20: недійсний ітератор блоку назовні не видно; 279:36: `Fail(OK)` лишає той самий стан. `bloom_filter.cc` 108:9: зсуви ключів рахуються від поточного кінця буфера, тож лишаються правильними.

**Ємність, момент звільнення, швидкість (8).** `dbformat.cc` 19:27, `bloom_filter.cc` 101:24: `reserve`. `db_impl.cc` 782:10, 787:15, `version_set.cc` 447:12, 502:20: `wal::Writer` або вже закритий файл звільняється пізніше. `lock_free_ptr.h` 108:17, 109:19: потоки починають пошук вільного слота з іншого списку; від цього залежить лише те, як часто вони зустрічаються.

**Той самий код помилки, інший текст (7).** `block.cc` 14:23, `table.cc` 22:17: ту саму довжину відхиляє наступна перевірка. `table.cc` 113:42, `format.cc` 72:23, 76:24: дані за межею відхиляє перевірка CRC блоку. `env_std.cc` 95:9, 105:9: замість власного повідомлення про каталог повертається помилка системи.

**Недосяжне на практиці (8).** `block.cc` 15:16, 15:23: блок від 4 ГіБ. `skiplist.h` 184:34, 205:34, 224:34: висота списку від 15, тобто порядку 4¹⁴ записів; 251:40: лише висота 16. `skiplist.h` 164:21: `nullptr` пишеться за останню ланку вузла — у частину арени, яку ще не видано і яку наступний запис перезапише; вийти за межі блоку арени може лише вузол у самому його кінці. `env_std.cc` 418:9: інший процес мав би видалити файл бази між двома сусідніми викликами.

**Вбиває лише `lsm_syscall_tests` (2).** Mull запускає одну програму, `lsm_tests`, а перехоплення системних викликів живе в окремій. `env_std.cc` 211:56: після короткого читання `pread` просить забагато (`SyscallTest.ShortReadsAreContinued`). `env_std.cc` 260:11: `fsync` не викликається (`SyscallTest.EveryErrorIsReportedWithItsReason`). Обидві зміни перевірено вручну.

**Що знайшов цей розбір.** Мутанти, які змінювали поведінку, отримали тести:

| Прогалина | Тест |
|---|---|
| новий `Seek` після пошкодженого ключа або запису блоку знову показував дані | `IteratorMalformedKeyTest.ScanStopsForGood`, `CraftedBlockTest.ErrorsAreSticky` |
| файл, який не вдалося створити, міг лишитися в каталозі | `WriteStringToFileTest.FailedWriteLeavesNoFile`, `VersionSetTest.ManifestThatCannotBeWrittenIsRemoved`, `EngineTest.FailedLogCreationAtOpenLeavesNoFile`, `FailedLogCreationFailsOneWriteOnly` |
| файл видаляють, не закривши: на Windows він лишається | правило Windows у `FaultInjectionEnv`: відкритий файл не видаляється і не перейменовується (дефект 26) |
| два читачі на одному слоті `LockFreeSharedPtr` | `LockFreeSharedPtrTest.ReadersWithTheSameListOfSlots` |
| `Seek` назад із кінця таблиці в той самий блок | `TableTest.SeekBackFromTheEnd` |
| запис у таблицю після помилки | `TableTest.NothingIsAddedAfterAnError`, `EveryFailedWriteIsReported` |
| запис MANIFEST з непорожнім ключем | `VersionSetTest.ManifestRecordThatIsNotAnEditIsCorruption` |
| `Get` читає таблиці, які не можуть мати ключа | `VersionTest.GetReadsOnlyTablesThatCanHoldTheKey` |
| друга фонова помилка замінює першу | `EngineHeldCompactionTest.LaterErrorsDoNotReplaceTheFirst` |
| файл отримав дескриптор 0, бо стандартний ввід закрито | `StdEnvTest.DescriptorZeroIsLikeAnyOther` |

**Mull 0.39.1.** Рецензент міряв цією версією, тож її запущено теж (clang 18, Ubuntu 24.04): 1 962 мутантів, вижило 134, **93.2 %**, кожен модуль вище свого порога. Вона додатково замінює виклики на ненульове значення і прибирає виклики методів. Мутанти, яких немає в списках вище:

- *подвійна перевірка — той самий статус перевіряється ще раз далі:* `compaction.cc` 153:14, 163:11; `builder.cc` 118:12; `table_builder.cc` 92:7; `recovery.cc` 125:9; `log_reader.cc` 90:12;
- *умова завжди істинна:* `recovery.cc` 125:19, `db_impl.cc` 606:9 — порожню MemTable рушій не скидає; `block.cc` 191:11;
- *вбиває тест, якого немає в наборі модуля:* `db_impl.cc` 578:33, 713:39 (`EngineFaultTest`); `env_std.cc` 133:10, 255:12, 447:9 (`lsm_syscall_tests`);
- *вбиває тест, який пропускається, коли його запускає root, як у цьому прогоні:* `env_std.cc` 374:9, 387:11, 438:12 (`StdEnvTest.RefusedRemoveAndRenameAreIOErrors`, `UnsearchableDirectoryIsIOErrorNotNotFound`);
- *мутант читає значення, якого немає (невизначена поведінка), і воно випадково дає правильну гілку:* `env_std.cc` 92:7, 95:7, 105:7, 108:7, 352:12, 396:9, 399:9; `dbformat.cc` 26:8; `version_set.cc` 171:9, 176:7;
- *швидкість:* `lock_free_ptr.h` 113:25 — усі потоки в одному списку; `block.cc` 163:39 — пошук починається з початку блоку;
- *змінено копію шаблону, якої програма не викликає:* `lru_cache.h` 54:5;
- *видалення відсутнього імені нічого не робить:* `mem_env.cc` 202:9.

**`src/util/sha256.cc` (фаза 5, 9.2, п. 31).** Job `mutation-util` тепер запускає й `Sha256Test.*`, `HmacSha256Test.*` і `HexEncodeTest.*`. Локальний прогін Mull 0.34.2 на модулі `util`: 317 мутантів, вижило 17, **94.6 %**; із них 13 — у `sha256.cc`. Мутант `key.size() > kBlockSize` → `>=` вбив новий тест `HmacSha256Test.KeysAtTheBlockSize` (ключі на 64 і 65 байтів); решта:

- *еквівалентний:* 53:33 і 57:44 — `^` → `|` у функціях Ch і Maj (доданки Ch не перетинаються, а Maj з `|` побітово та сама); 82:17, 94:12, 97:9 — повний блок стискається пізніше, або копіюється 0 байтів;
- *змінюється лише ємність рядка:* 164:21, 164:28;
- *мутант пише або читає за межами масиву (невизначена поведінка), а результат випадково правильний:* 37:21, 41:22, 113:21, 143:24, 151:24 (`<` → `<=` у циклах по `std::array`), 138:53 (копіюється 42 байти 32-байтового хешу).

**`src/db/` (фази 2–6).** Фільтр job `mutation-db` спершу не мав тестів бази в об'єктному сховищі, тож у CI бал модуля впав до 49 %. З доданими наборами (`DisklessTest.*`, `ReplicaTest.*`, `CheckpointTest.*`, `CloneTest.*`, `ObjectLogTest.*`, `TableStoreEnvTest.*` тощо) CI дав 989 мутантів, вижило 158, **84 %**. Мутантів цього коду, що вижили, ще не розібрано поодинці, як того вимагає G-02; найбільше їх у `db_impl.cc` (49), `version_set.cc` (28), `table_store.cc` (20) і `db_checkpoint.cc` (16).
