// buc.cpp - computes the iceberg cube with the BUC algorithm, using several
// threads. Works also when the fact table and the results do not fit in memory.
//
// Compile: make             uses one thread per processor core
//          make nothreads   uses one thread
//
// Usage: ./buc [-t threads] [-c when] [switches] factfile minsup outdir [memoryMB] [maxRows]
//   threads   how many threads to use, whichever way it was compiled
//   when      when to collapse duplicates (merge identical rows into one):
//             never, auto (the default: only where it seems to pay off) or always
//   outdir    the folder for the views, or - to count the results only
//   memoryMB  the most memory to use (default: half of the computer's memory)
//   maxRows   the most rows to keep in memory at once. Only for tests: it makes
//             a small table take the same path as one that does not fit.
//
// The switches turn one optimization off, or change it, so that timing.sh can time
// the program with and without it. The results are the same with all of them. The
// first choice is what buc does without the switch.
//   -stop on|off      stop countingSort early if no group reaches minsup
//   -sort mix|counting|comparison|k
//                     how to partition: mix sorts by comparing when there are fewer
//                     rows than a quarter of the cardinality (5.3). A number k
//                     does the same with 1/k of the cardinality
//   -one on|off       the shortcut for a group of one row (Figure 5, line 2)
//   -order largest|smallest|file
//                     which dimension goes first (5.3.1); file is A, B, C, ...
//   -batch off|on     let countingSort read the values of 256 rows first and count
//                     them afterwards (see readValues)
//   -buffer bytes     how much to collect per view before writing (16384). With 1,
//                     every result tuple is written on its own
//   -read plain|mmap  how to read the temporary files: copy them with pread, or
//                     map them into memory
// Two more only measure, and make buc slower:
//   -parts off|on     also print how much of the time went to partitioning
//   -cold off|on      really write the temporary files to the disk and read them
//                     from it, instead of from the system's copy in memory
//
// Output: one binary file per view in outdir (none, A, B, AB, ...).
// Each record is: the view's dimension values (2 bytes each, in letter order),
// then the count (4 bytes), then the sum (8 bytes). ./printview shows it as text.
// With more than one thread the order of the records differs from run to run.
//
// If the table does not fit, temporary files go to a folder buc_tmp_XXXXXX in
// the current folder. It is deleted at the end.
//
// "Figure 5", "5.3" and "5.4" in the comments refer to the paper
// (Beyer and Ramakrishnan, SIGMOD 1999).

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <vector>

const int MAX_BLOCK_ROWS = 64 * 1024;      // most rows in one block on disk
const uint32_t BATCH = 256;                // rows that -batch on reads at a time
const int64_t MB = 1024 * 1024;
const int64_t PROGRAM_MEMORY = 4 * MB;     // roughly, the program and its libraries
const int FILE_LOCKS = 256;                // locks that the views' files share

// A thread gives work away only if it is at least this much, counted as rows
// times views. For less, handing it over costs more than doing it. test.sh
// compiles with -DMIN_SHARED_WORK=0, so that even tiny tables are shared.
#ifndef MIN_SHARED_WORK
#define MIN_SHARED_WORK 1000000
#endif

// When to collapse duplicates (-c). With "auto" we first try a sample of the rows,
// one in SAMPLE_PART. If at least MIN_SAMPLE_MERGED of the sample disappears, we
// collapse all the rows, but stop if more than MOST_LEFT of them would be left.
// The two numbers belong together: if every combination of values is equally
// likely, 5% in the sample means about half of all the rows.
enum CollapseMode { NEVER, AUTO, ALWAYS };
const int SAMPLE_PART = 16;
const double MIN_SAMPLE_MERGED = 0.05;
const double MOST_LEFT = 0.5;
const int64_t MIN_COLLAPSE_ROWS = 1000;    // with fewer rows, "auto" does not try

// How many threads to use without -t. 0 means one per processor core.
// "make nothreads" compiles with -DDEFAULT_THREADS=1.
#ifndef DEFAULT_THREADS
#define DEFAULT_THREADS 0
#endif

// ---------------------------------------------------------------------------
// Shared data. It is filled in before the threads start and only read after
// that, so the threads can use it without locks.
// Dimensions are always numbered by their letter: 0 = A, 1 = B, 2 = C, ...
// ---------------------------------------------------------------------------
int D;                           // number of dimensions
std::vector<int> card;           // values of dimension d are 0 to card[d] - 1
std::vector<int> order;          // order[0] is the dimension BUC uses first
uint32_t minsup;
bool writeFiles;                 // false when outdir is "-"
std::string outDir;
int64_t memoryLimit;             // bytes
int64_t maxRowsForTests = 0;     // 0 means no such limit
int numThreads;
int bufferSize;                  // bytes collected per view before writing
CollapseMode collapseMode = AUTO;
int64_t sharedTableBytes = 0;    // the fact table, if it is in memory

// The switches for the timing experiments (see the top of the file).
enum OrderMode { LARGEST, SMALLEST, FILE_ORDER };
bool earlyStop = true;           // -stop
int64_t sortSwitch = 4;          // -sort: compare if rows < cardinality / this
bool alwaysCount = false;        // -sort counting
bool alwaysCompare = false;      // -sort comparison
std::vector<uint32_t> compareBelow;   // filled from these three: partition by
                                 // dimension d by comparing if rows < compareBelow[d]
bool oneRowShortcut = true;      // -one
bool batchReads = false;         // -batch
OrderMode orderMode = LARGEST;   // -order
int maxBuffer = 16 * 1024;       // -buffer: most bytes collected per view
bool useMmap = false;            // -read mmap
bool timeParts = false;          // -parts
bool coldFiles = false;          // -cold

// A table, or a piece of one, in memory. There are two kinds:
//   normal      each row is one row of the fact table, with its measure
//   collapsed   each row stands for counts[r] identical rows of the fact table,
//               and sums[r] is the sum of their measures
struct Table {
    int width = 0;                   // how many dimensions it holds
    std::vector<int> column;         // dimension d is in column[d]
    std::vector<uint16_t> cells;     // column c of row r is cells[r * width + c]
    std::vector<int> measures;       // only in a normal table
    bool collapsed = false;
    std::vector<uint32_t> counts;    // only in a collapsed table
    std::vector<int64_t> sums;       // only in a collapsed table
    // We have already collapsed the duplicates on order[triedFrom], ...,
    // order[D - 1], or seen that it is not worth it. -1: not tried.
    int triedFrom = -1;
};

uint32_t rowsOf(const Table &t) {
    return (uint32_t)(t.collapsed ? t.counts.size() : t.measures.size());
}

// ---------------------------------------------------------------------------
// Data that changes while BUC runs. Each thread has its own Worker, so no thread
// can disturb the values or the counters of another.
// ---------------------------------------------------------------------------
struct Buffer {
    std::vector<char> bytes;     // empty until the view gets its first record
    int used = 0;                // how many bytes are filled
};

struct Worker {
    std::vector<uint16_t> outputRec;             // current value of each dimension
    std::vector<std::vector<uint32_t>> counts;   // counts[d][v]: rows with value v
    std::vector<std::vector<uint32_t>> tuples;   // the same, but a collapsed row
                                                 // counts as all the rows in it
    std::vector<uint32_t> position;              // used only inside countingSort
    uint32_t *temp = NULL;                       // used only inside countingSort
    std::shared_ptr<const Table> table;          // the table it is working on
    int64_t tableBytes = 0;                      // its size, if this thread made it
    std::vector<Buffer> buffers;                 // one for each view
    long long written = 0;                       // result tuples so far
    // Only with -parts on:
    double sortSeconds = 0;                      // time spent partitioning
    long long sorts = 0;                         // how many times we partitioned
    long long sortedRows = 0;                    // how many rows that was in total
    long long stoppedRows = 0;                   // of these, not moved: early stop
};

// ---------------------------------------------------------------------------
// Dividing the memory
//
//   memoryLimit = the program + tableMemory()
//                 + for each thread: one output buffer per view + counters
//
// tableMemory() is what is left for rows. If the table fits in it, all threads
// share the one table. If not, each thread gets an equal part, threadMemory(),
// and works on its own piece of the table.
// ---------------------------------------------------------------------------

// What the buffers and the counters of all threads take, plus the program.
int64_t fixedMemory() {
    int64_t perThread = 0;
    if (writeFiles) {
        // 16 is what malloc itself needs for each buffer.
        perThread += (int64_t)(1 << D) * (bufferSize + (int64_t)sizeof(Buffer) + 16);
    }
    int largest = 0;
    for (int c : card) {
        perThread += 8 * (int64_t)c;         // Worker.counts and Worker.tuples
        largest = std::max(largest, c);
    }
    perThread += 4 * (int64_t)largest;       // Worker.position
    return PROGRAM_MEMORY + numThreads * perThread;
}

int64_t tableMemory() {
    return memoryLimit - fixedMemory();
}

int64_t threadMemory() {
    return tableMemory() / numThreads;
}

// Chooses bufferSize. The output buffers get at most a quarter of the memory.
// There are 2^D of them in each thread, so they must become smaller when D or
// the number of threads is large. If there is not even 1 MB for each thread's
// rows, it uses fewer threads.
void divideMemory() {
    while (true) {
        int64_t size = memoryLimit / 4 / (1 << D) / numThreads;
        int64_t largestRecord = 2 * D + 4 + 8;
        size = std::min(size, (int64_t)maxBuffer);
        bufferSize = (int)std::max(size, largestRecord);
        if (threadMemory() >= MB) {
            return;
        }
        if (numThreads == 1) {
            fprintf(stderr, "Error: this table needs a memory limit of at least %lld MB\n",
                    (long long)(fixedMemory() / MB + 2));
            exit(1);
        }
        numThreads--;
    }
}

// How many rows with this many dimensions one thread can process on its own.
// Each needs 2 bytes per dimension, 4 for the measure, and 4 + 4 for its row
// number in "rows" and in "temp". An eighth of the memory is for the block that
// is being read from disk.
int64_t rowsThatFit(int width) {
    int64_t rows = threadMemory() / 8 * 7 / (2 * width + 12);
    if (maxRowsForTests > 0) {
        rows = std::min(rows, maxRowsForTests);
    }
    return rows;
}

// What one row of a collapsed table takes: its values, count and sum.
int64_t collapsedRowBytes(int width) {
    return 2 * width + 4 + 8;
}

// While we collapse, each row also needs up to 24 bytes in Collapser.slots.
int64_t collapsingRowBytes(int width) {
    return collapsedRowBytes(width) + 24;
}

// How many different rows one thread can have when it loads a table from disk
// and collapses it at the same time.
int64_t collapsedRowsThatFit(int width) {
    int64_t rows = threadMemory() / 8 * 7 / collapsingRowBytes(width);
    if (maxRowsForTests > 0) {
        rows = std::min(rows, maxRowsForTests);
    }
    return rows;
}

// How many bytes this thread still has for a new collapsed table, while it works
// on n row numbers ("rows" and "temp", 4 bytes each).
int64_t spareMemory(const Worker &w, uint32_t n) {
    int64_t mine = (tableMemory() - sharedTableBytes) / numThreads / 8 * 7;
    return mine - 8 * (int64_t)n - w.tableBytes;
}

// How many rows the fact table can have for all threads to share it in memory.
// The values are there once, but each thread may need its own row numbers.
int64_t rowsToShare() {
    int64_t rows = tableMemory() / 8 * 7 / (2 * D + 4 + 8 * (int64_t)numThreads);
    if (maxRowsForTests > 0) {
        rows = std::min(rows, maxRowsForTests);
    }
    return rows;
}

// How many rows to collect before writing them to disk as one block, when
// this many files are being written at the same time.
uint32_t chooseBlockRows(int width, int64_t files) {
    int64_t rowBytes = 2 * width + 4;
    int64_t rows = std::min(threadMemory() / 8, threadMemory() / 2 / files) / rowBytes;
    rows = std::min(rows, (int64_t)MAX_BLOCK_ROWS);
    rows = std::min(rows, rowsThatFit(width));
    return (uint32_t)std::max(rows, (int64_t)1);
}

// ---------------------------------------------------------------------------
// Tables on disk
//
// The file is a list of blocks. A block has blockRows rows, except the last one
// which may have fewer. Inside a block the values are stored column by column:
// first all the measures, then all values of dims[0], then all of dims[1], ...
// This way we can read only the dimensions we still need and skip the others.
// ---------------------------------------------------------------------------
struct DiskTable {
    std::string file;
    std::vector<int> dims;       // the dimensions it holds, in the file's order
    uint32_t blockRows = 0;
    int64_t rows = 0;
    int64_t sum = 0;             // of all the measures
};

std::mutex tempLock;             // protects tempDir and tempFiles
std::string tempDir = "";        // empty until we need it
int tempFiles = 0;               // how many we have created; they are named 0, 1, ...
std::atomic<int64_t> tempBytes{0};   // how much we have written to them
std::atomic<int> splits{0};          // how many times we split a table

// Runs when the program ends, also after an error.
void deleteTempFiles() {
    for (int i = 0; i < tempFiles; i++) {
        remove((tempDir + "/" + std::to_string(i)).c_str());   // may be gone already
    }
    rmdir(tempDir.c_str());
}

// Ends the program after an error in any thread. exit() is not safe while other
// threads run, because it destroys the global variables they are using. _exit()
// does not touch them, so here we delete the temporary files ourselves.
void stopProgram() {
    static std::mutex onlyOne;
    onlyOne.lock();              // never unlocked: a second thread waits here
    tempLock.lock();             // no new temporary files from now on
    if (tempDir != "") {
        deleteTempFiles();
    }
    _exit(1);
}

std::string newTempFile() {
    std::lock_guard<std::mutex> guard(tempLock);
    if (tempDir == "") {
        char name[] = "buc_tmp_XXXXXX";      // mkdtemp replaces the X's
        if (mkdtemp(name) == NULL) {
            perror("temporary folder");
            exit(1);
        }
        tempDir = name;
        atexit(deleteTempFiles);
    }
    return tempDir + "/" + std::to_string(tempFiles++);
}

// Writes a DiskTable. It collects one block in memory and then adds it to the
// file. The file is open only during that moment, so there can be thousands of
// writers without having thousands of open files.
struct TableWriter {
    DiskTable table;
    std::vector<int> measures;       // the current block
    std::vector<uint16_t> cells;     // dims[k] of row r is cells[k * blockRows + r]
    uint32_t used = 0;               // rows in the current block
};

void startWriter(TableWriter &out, const std::vector<int> &dims, uint32_t blockRows) {
    out.table.file = newTempFile();
    out.table.dims = dims;
    out.table.blockRows = blockRows;
    out.measures.resize(blockRows);
    out.cells.resize(blockRows * dims.size());
}

void writeBlock(TableWriter &out) {
    const char *name = out.table.file.c_str();
    FILE *f = fopen(name, "ab");
    if (f == NULL) {
        perror(name);
        stopProgram();
    }
    size_t width = out.table.dims.size();
    size_t done = fwrite(out.measures.data(), 4, out.used, f);
    for (size_t k = 0; k < width; k++) {
        done += fwrite(&out.cells[k * out.table.blockRows], 2, out.used, f);
    }
    if (fclose(f) != 0 || done != out.used * (width + 1)) {
        fprintf(stderr, "Error: could not write all of %s (is the disk full?)\n", name);
        stopProgram();
    }
    tempBytes += (int64_t)out.used * (2 * width + 4);
    out.used = 0;
}

// Adds one row. values[k] is its value in dims[k].
void addRow(TableWriter &out, const uint16_t *values, int measure) {
    size_t cell = out.used;
    for (size_t k = 0; k < out.table.dims.size(); k++) {
        out.cells[cell] = values[k];
        cell += out.table.blockRows;
    }
    out.measures[out.used] = measure;
    out.used++;
    out.table.rows++;
    out.table.sum += measure;
    if (out.used == out.table.blockRows) {
        writeBlock(out);
    }
}

// Only with -cold on. Linux keeps the files we use in free memory, so reading a
// file that we have just written normally does not touch the disk. This waits until
// the file is really on the disk, and then asks Linux to forget its copy.
void dropFromCache(const DiskTable &table) {
    int file = open(table.file.c_str(), O_RDONLY);
    if (file < 0 || fdatasync(file) != 0 ||
        posix_fadvise(file, 0, 0, POSIX_FADV_DONTNEED) != 0) {
        fprintf(stderr, "Error: -cold does not work with %s\n", table.file.c_str());
        stopProgram();
    }
    close(file);
}

// Writes the last block and returns the finished table.
DiskTable finishWriter(TableWriter &out) {
    if (out.used > 0) {
        writeBlock(out);
    }
    if (coldFiles) {
        dropFromCache(out.table);
    }
    return out.table;
}

// Reads a DiskTable block by block, only the columns we ask for. There are two ways:
//   plain   pread copies each column from the file to our own array, "cells"
//   mmap    the whole file gets addresses in memory, as if it were an array. There
//           is nothing to copy: "column" points straight into the file, and Linux
//           brings each part from the disk when we touch it
struct TableReader {
    const DiskTable *table;
    int file;
    char *map = NULL;                // where the file is mapped; NULL with plain
    bool wantMeasures;
    std::vector<int> wanted;         // the dimensions to read
    std::vector<int> place;          // wanted[k] is column place[k] of the file
    int part = 1;                    // 16: read only the first 1/16 of each block
    int64_t rowsBefore = 0;          // rows in the blocks we have already passed
    // The current block:
    uint32_t n = 0;                  // its rows that we have read
    std::vector<int> measures;
    std::vector<const uint16_t *> column;   // wanted[k] of row r is column[k][r]
    std::vector<uint16_t> cells;     // what "column" points to; empty with mmap
};

// How many bytes the table's file has.
size_t fileBytes(const DiskTable &table) {
    return (size_t)table.rows * (2 * table.dims.size() + 4);
}

void startReader(TableReader &in, const DiskTable &table,
                 const std::vector<int> &wanted, bool wantMeasures) {
    in.table = &table;
    in.wanted = wanted;
    in.wantMeasures = wantMeasures;
    for (int d : wanted) {
        size_t k = 0;
        while (table.dims[k] != d) {
            k++;
        }
        in.place.push_back((int)k);
    }
    in.column.resize(wanted.size());
    if (wantMeasures) {
        in.measures.resize(table.blockRows);
    }
    in.file = open(table.file.c_str(), O_RDONLY);
    if (in.file < 0) {
        perror(table.file.c_str());
        stopProgram();
    }
    if (useMmap && table.rows > 0) {
        void *map = mmap(NULL, fileBytes(table), PROT_READ, MAP_PRIVATE, in.file, 0);
        if (map == MAP_FAILED) {
            perror("mmap");
            stopProgram();
        }
        in.map = (char *)map;
        // We read from the start to the end, so Linux can fetch the next part early.
        madvise(map, fileBytes(table), MADV_SEQUENTIAL);
    } else {
        in.cells.resize(table.blockRows * wanted.size());
    }
}

void closeReader(TableReader &in) {
    if (in.map != NULL) {
        munmap(in.map, fileBytes(*in.table));
    }
    close(in.file);
    if (coldFiles) {
        dropFromCache(*in.table);    // the next read must use the disk again
    }
}

// Reads "bytes" bytes that start at "offset" in the file.
void readAt(int file, void *to, size_t bytes, int64_t offset) {
    char *p = (char *)to;
    while (bytes > 0) {
        ssize_t got = pread(file, p, bytes, offset);   // may return fewer bytes
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got <= 0) {
            fprintf(stderr, "Error: could not read a temporary file\n");
            stopProgram();
        }
        p += got;
        bytes -= got;
        offset += got;
    }
}

// Reads the next block. Returns false, and closes the file, if there is none.
bool readBlock(TableReader &in) {
    const DiskTable &t = *in.table;
    if (in.rowsBefore == t.rows) {
        closeReader(in);
        return false;
    }
    int64_t blockStart = in.rowsBefore * (int64_t)(2 * t.dims.size() + 4);
    uint32_t blockRows = (uint32_t)std::min((int64_t)t.blockRows, t.rows - in.rowsBefore);
    in.n = (blockRows + in.part - 1) / in.part;      // rounded up
    if (in.wantMeasures && in.map != NULL) {
        // Copied also with mmap: an int's address must be a multiple of 4, and in
        // the file it may not be.
        memcpy(in.measures.data(), in.map + blockStart, 4 * (size_t)in.n);
    } else if (in.wantMeasures) {
        readAt(in.file, in.measures.data(), 4 * (size_t)in.n, blockStart);
    }
    for (size_t k = 0; k < in.wanted.size(); k++) {
        // Before this column there are 4 bytes per row of measures and 2 bytes
        // per row for every column in front of it.
        int64_t offset = blockStart + (int64_t)blockRows * (4 + 2 * in.place[k]);
        if (in.map != NULL) {
            in.column[k] = (const uint16_t *)(in.map + offset);
        } else {
            readAt(in.file, &in.cells[k * t.blockRows], 2 * (size_t)in.n, offset);
            in.column[k] = &in.cells[k * t.blockRows];
        }
    }
    in.rowsBefore += blockRows;
    return true;
}

// ---------------------------------------------------------------------------
// Reading the fact table
// ---------------------------------------------------------------------------

// Counts the numbers on the first line, then goes back to the file's start.
int countFields(FILE *in) {
    int fields = 0;
    bool insideNumber = false;
    int c;
    while ((c = fgetc(in)) != EOF && c != '\n') {
        bool isSpace = (c == ' ' || c == '\t' || c == '\r');
        if (!isSpace && !insideNumber) {
            fields++;
        }
        insideNumber = !isSpace;
    }
    rewind(in);
    return fields;
}

// Reads the next integer into x. Returns 1 if it did, 0 at the end of the file
// and -1 if the text is not an integer. It does the job of fscanf("%d"), faster.
int readInt(FILE *in, int &x) {
    int c = getc_unlocked(in);
    while (c == ' ' || c == '\n' || c == '\t' || c == '\r') {
        c = getc_unlocked(in);
    }
    if (c == EOF) {
        return 0;
    }
    bool negative = (c == '-');
    if (negative) {
        c = getc_unlocked(in);
    }
    if (c < '0' || c > '9') {
        return -1;
    }
    long long value = 0;
    while (c >= '0' && c <= '9') {
        value = value * 10 + (c - '0');
        if (value > INT_MAX) {
            return -1;
        }
        c = getc_unlocked(in);
    }
    if (c != ' ' && c != '\n' && c != '\t' && c != '\r' && c != EOF) {
        return -1;               // for example 12abc or 1.5
    }
    x = negative ? (int)-value : (int)value;
    return 1;
}

void badInput(const char *fileName, const char *problem) {
    fprintf(stderr, "Error: %s: %s\n", fileName, problem);
    exit(1);
}

// Reads the fact table and fills D and card. If it fits, it ends up in
// "table" and the function returns true. If not, it ends up in "disk" and the
// function returns false.
bool readTable(const char *fileName, Table &table, DiskTable &disk) {
    FILE *in = fopen(fileName, "r");
    if (in == NULL) {
        perror(fileName);
        exit(1);
    }
    D = countFields(in) - 1;     // the last field is the measure
    if (D < 1 || D > 26) {
        badInput(fileName, "expected 1 to 26 dimensions and a measure");
    }
    divideMemory();
    int64_t mostRows = rowsToShare();

    // Reserve the space once, so that the vectors never have to grow: growing
    // needs the old and the new copy in memory together. A number and the space
    // after it take at least 2 characters, which limits how many rows the file has.
    struct stat info;
    int64_t reserved = mostRows;
    if (fstat(fileno(in), &info) == 0) {
        reserved = std::min(reserved, (int64_t)info.st_size / (2 * (D + 1)) + 1);
    }
    table.cells.reserve(reserved * D);
    table.measures.reserve(reserved);
    table.width = D;
    std::vector<int> letters;    // 0, 1, 2, ...: the file has them in letter order
    for (int d = 0; d < D; d++) {
        letters.push_back(d);
    }
    table.column = letters;

    // Moves the rows we have from memory to disk.
    TableWriter out;
    bool onDisk = false;
    auto moveToDisk = [&]() {
        startWriter(out, letters, chooseBlockRows(D, 1));
        for (size_t r = 0; r < table.measures.size(); r++) {
            addRow(out, &table.cells[r * D], table.measures[r]);
        }
        table = Table();         // frees its memory
        onDisk = true;
    };

    std::vector<int> largest(D, 0);          // largest value of each dimension
    std::vector<uint16_t> row(D);
    int64_t rows = 0;
    int x;
    int result;
    int field = 0;               // which field of the row comes next
    while ((result = readInt(in, x)) == 1) {
        if (field < D) {
            if (x < 0 || x > 65535) {
                badInput(fileName, "dimension values must be 0 to 65535");
            }
            row[field] = (uint16_t)x;
            largest[field] = std::max(largest[field], x);
            field++;
        } else {
            if (!onDisk && rows == mostRows) {
                moveToDisk();
            }
            if (onDisk) {
                addRow(out, row.data(), x);
            } else {
                table.cells.insert(table.cells.end(), row.begin(), row.end());
                table.measures.push_back(x);
            }
            rows++;
            field = 0;
        }
    }
    if (result != 0 || ferror(in) || field != 0) {
        badInput(fileName, "bad value or incomplete row");
    }
    fclose(in);
    if (rows > UINT32_MAX) {
        badInput(fileName, "too many rows");
    }

    for (int d = 0; d < D; d++) {
        card.push_back(largest[d] + 1);
    }
    // Now that card is known, the counters take some memory too. Check again.
    divideMemory();
    if (!onDisk && rows > rowsToShare()) {
        moveToDisk();
    }
    if (onDisk) {
        disk = finishWriter(out);
    }
    return !onDisk;
}

// ---------------------------------------------------------------------------
// Writing the views
// ---------------------------------------------------------------------------

// Turns a view's bitmask into its file name: bits 0, 1 and 3 give "ABD".
std::string viewFile(int view) {
    std::string name = "";
    for (int d = 0; d < D; d++) {
        if (view & (1 << d)) {
            name += (char)('A' + d);
        }
    }
    if (name == "") {
        name = "none";
    }
    return outDir + "/" + name;
}

// Creates every view's file, empty. Views without results stay empty.
void createFiles() {
    if (mkdir(outDir.c_str(), 0755) != 0 && errno != EEXIST) {
        perror(outDir.c_str());
        exit(1);
    }
    for (int view = 0; view < (1 << D); view++) {
        FILE *out = fopen(viewFile(view).c_str(), "wb");
        if (out == NULL) {
            perror(viewFile(view).c_str());
            exit(1);
        }
        fclose(out);
    }
}

// While a thread adds to a view's file, it holds the lock of that view. Otherwise
// two threads could mix their bytes in the same file. Views 0, 256, 512, ...
// share a lock, which is still correct and avoids having 2^D locks.
std::mutex fileLocks[FILE_LOCKS];

// Adds a buffer's bytes to the end of its view's file and empties the buffer.
// The file is open only during this call, so we never have 2^D files open.
void flushBuffer(int view, Buffer &b) {
    std::lock_guard<std::mutex> guard(fileLocks[view % FILE_LOCKS]);
    std::string name = viewFile(view);
    FILE *out = fopen(name.c_str(), "ab");
    if (out == NULL) {
        perror(name.c_str());
        stopProgram();
    }
    size_t done = fwrite(b.bytes.data(), 1, b.used, out);
    if (fclose(out) != 0 || done != (size_t)b.used) {
        fprintf(stderr, "Error: could not write all of %s\n", name.c_str());
        stopProgram();
    }
    b.used = 0;
}

// Adds one result tuple to the view's buffer (Figure 5, line 3).
void writeRecord(Worker &w, int view, uint32_t count, int64_t sum) {
    w.written++;
    if (!writeFiles) {
        return;
    }
    Buffer &b = w.buffers[view];
    if (b.bytes.empty()) {
        b.bytes.resize(bufferSize);
    }
    int largestRecord = 2 * D + 4 + 8;
    if (b.used + largestRecord > bufferSize) {
        flushBuffer(view, b);
    }

    char *p = &b.bytes[b.used];
    for (int d = 0; d < D; d++) {        // letter order, whatever order[] says
        if (view & (1 << d)) {
            memcpy(p, &w.outputRec[d], 2);
            p += 2;
        }
    }
    memcpy(p, &count, 4);
    memcpy(p + 4, &sum, 8);
    b.used = (int)(p + 12 - b.bytes.data());
}

// ---------------------------------------------------------------------------
// Partitioning in memory: putting rows with the same value of dimension d together
// ---------------------------------------------------------------------------

// The value of dimension d in a row.
inline uint16_t valueOf(const Table &t, uint32_t row, int d) {
    return t.cells[(size_t)row * t.width + t.column[d]];
}

// Copies the values of dimension d in n rows to "values". With -batch on,
// countingSort reads BATCH rows at a time with this, and counts them afterwards.
//
// Why: the rows of a group are spread over the table, so most reads must wait for
// the main memory. A processor can wait for many reads at once, but some computers
// have a security setting (against "Speculative Store Bypass") with which no read
// may start while the address of an earlier write is unknown. In "count[value]++"
// the address depends on the value we are waiting for, so each read waits for the
// one before it. Here we write to values[0], values[1], ..., which are known.
void readValues(const Table &t, const uint32_t *rows, uint32_t n, int d, uint16_t *values) {
    const uint16_t *column = t.cells.data() + t.column[d];
    size_t width = t.width;
    for (uint32_t i = 0; i < n; i++) {
        values[i] = column[rows[i] * width];
    }
}

// Step 1 of countingSort with -batch on.
void countInBatches(Worker &w, const Table &t, const uint32_t *rows, uint32_t n, int d) {
    uint16_t values[BATCH];
    uint32_t tuples[BATCH];              // only for a collapsed table
    for (uint32_t k = 0; k < n; k += BATCH) {
        uint32_t size = std::min(n - k, BATCH);
        readValues(t, rows + k, size, d, values);
        for (uint32_t i = 0; i < size; i++) {
            w.counts[d][values[i]]++;
        }
        if (t.collapsed) {
            for (uint32_t i = 0; i < size; i++) {
                tuples[i] = t.counts[rows[k + i]];
            }
            for (uint32_t i = 0; i < size; i++) {
                w.tuples[d][values[i]] += tuples[i];
            }
        }
    }
}

// Step 4 of countingSort with -batch on.
void placeInBatches(Worker &w, const Table &t, const uint32_t *rows, uint32_t n, int d) {
    uint16_t values[BATCH];
    uint32_t *temp = w.temp;
    uint32_t *position = w.position.data();
    for (uint32_t k = 0; k < n; k += BATCH) {
        uint32_t size = std::min(n - k, BATCH);
        readValues(t, rows + k, size, d, values);
        for (uint32_t i = 0; i < size; i++) {
            uint32_t to = position[values[i]];
            position[values[i]] = to + 1;
            temp[to] = rows[k + i];
        }
    }
}

// CountingSort (Figure 5, line 6). Sorts the n row numbers by dimension d and
// leaves the size of each partition in w.counts[d]. In a collapsed table the size
// is not what we compare with minsup, so w.tuples[d] gets the real count.
// Returns false, without sorting, if every partition is smaller than minsup.
bool countingSort(Worker &w, const Table &t, uint32_t *rows, uint32_t n, int d) {
    std::vector<uint32_t> &count = w.counts[d];

    // 1. Count how many rows have each value.
    std::fill(count.begin(), count.end(), 0);
    if (t.collapsed) {
        std::fill(w.tuples[d].begin(), w.tuples[d].end(), 0);
    }
    if (batchReads) {
        countInBatches(w, t, rows, n, d);
    } else {
        for (uint32_t i = 0; i < n; i++) {
            count[valueOf(t, rows[i], d)]++;
        }
        if (t.collapsed) {
            for (uint32_t i = 0; i < n; i++) {
                w.tuples[d][valueOf(t, rows[i], d)] += t.counts[rows[i]];
            }
        }
    }

    // 2. The early stop: look for a partition that reaches minsup. If there is
    //    none, BUC would skip them all, so there is no reason to move the rows.
    if (earlyStop) {
        const std::vector<uint32_t> &tuples = t.collapsed ? w.tuples[d] : count;
        int v = 0;
        while (v < card[d] && tuples[v] < minsup) {
            v++;
        }
        if (v == card[d]) {
            return false;
        }
    }

    // 3. Find where each value's partition starts.
    uint32_t start = 0;
    for (int v = 0; v < card[d]; v++) {
        w.position[v] = start;
        start += count[v];
    }

    // 4. Put each row number in the next free place of its partition. "to" is
    //    there so that position[v] is read and written only once per row. This
    //    loop takes a large part of the time, and it is measurably faster so.
    uint32_t *temp = w.temp;
    uint32_t *position = w.position.data();
    if (batchReads) {
        placeInBatches(w, t, rows, n, d);
    } else {
        for (uint32_t i = 0; i < n; i++) {
            uint32_t row = rows[i];
            uint16_t v = valueOf(t, row, d);
            uint32_t to = position[v];
            position[v] = to + 1;
            temp[to] = row;
        }
    }
    memcpy(rows, temp, n * sizeof(uint32_t));
    return true;
}

// Sorts the n row numbers by dimension d by comparing values. For few rows.
void comparisonSort(const Table &t, uint32_t *rows, uint32_t n, int d) {
    std::sort(rows, rows + n, [&t, d](uint32_t a, uint32_t b) {
        return valueOf(t, a, d) < valueOf(t, b, d);
    });
}

double now() {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

// Sorts the row numbers by dimension d in one of the two ways. Returns false if
// countingSort stopped early. With -parts on it also measures the time.
bool sortRows(Worker &w, const Table &t, uint32_t *rows, uint32_t n, int d, bool compare) {
    double start = timeParts ? now() : 0;
    bool sorted = true;
    if (compare) {
        comparisonSort(t, rows, n, d);
    } else {
        sorted = countingSort(w, t, rows, n, d);
    }
    if (timeParts) {
        w.sortSeconds += now() - start;
        w.sorts++;
        w.sortedRows += n;
        w.stoppedRows += sorted ? 0 : n;
    }
    return sorted;
}

// ---------------------------------------------------------------------------
// Collapsing duplicates (5.4): merging identical rows into one
//
// A Collapser receives rows one by one and builds a collapsed table. To find out
// quickly whether it already has an identical row, it uses a hash table: the
// row's values are turned into a number, the hash, which says in which slot to
// look. A slot has the number of a row in the new table, or EMPTY. If the slot has
// a different row, we look in the next one, and so on.
// ---------------------------------------------------------------------------
const uint32_t EMPTY = UINT32_MAX;

struct Collapser {
    Table table;                     // the rows so far, all different
    std::vector<uint32_t> slots;     // the size is always a power of 2
    int64_t mostRows = 0;            // how many rows the table may have
};

// The dimensions order[start], ..., order[D - 1].
std::vector<int> dimsFrom(int start) {
    return std::vector<int>(order.begin() + start, order.end());
}

// Gives a table the columns order[start], ..., order[D - 1], in that order.
void setColumns(Table &t, int start) {
    std::vector<int> dims = dimsFrom(start);
    t.width = (int)dims.size();
    t.column.assign(D, -1);              // -1: not in this table
    for (int k = 0; k < t.width; k++) {
        t.column[dims[k]] = k;
    }
}

// Prepares to collapse rows on the dimensions from order[start] on.
void startCollapser(Collapser &c, int start, int64_t mostRows) {
    setColumns(c.table, start);
    c.table.collapsed = true;
    c.table.triedFrom = start;
    c.mostRows = mostRows;
    // reserve only sets addresses aside. Memory is used as the rows come.
    c.table.cells.reserve(mostRows * c.table.width);
    c.table.counts.reserve(mostRows);
    c.table.sums.reserve(mostRows);
    c.slots.assign(1024, EMPTY);
}

// The slot of the row with these values, or the empty slot where it should go.
size_t findSlot(const Collapser &c, const uint16_t *values) {
    int width = c.table.width;
    uint64_t hash = 0;
    for (int k = 0; k < width; k++) {
        hash = (hash + values[k] + 1) * 0x9E3779B97F4A7C15;  // a large odd number
    }
    hash ^= hash >> 32;                  // the upper bits are mixed best
    size_t last = c.slots.size() - 1;    // hash & last is hash % slots.size()
    size_t s = hash & last;
    while (c.slots[s] != EMPTY &&
           memcmp(&c.table.cells[(size_t)c.slots[s] * width], values, 2 * width) != 0) {
        s = (s + 1) & last;
    }
    return s;
}

// Adds a row that stands for "count" rows of the fact table. Returns false if it
// is a new row and the table already has mostRows.
bool collapseRow(Collapser &c, const uint16_t *values, uint32_t count, int64_t sum) {
    Table &t = c.table;
    size_t s = findSlot(c, values);
    if (c.slots[s] != EMPTY) {           // a duplicate
        t.counts[c.slots[s]] += count;
        t.sums[c.slots[s]] += sum;
        return true;
    }
    uint32_t row = rowsOf(t);
    if (row >= c.mostRows) {
        return false;
    }
    c.slots[s] = row;
    t.cells.insert(t.cells.end(), values, values + t.width);
    t.counts.push_back(count);
    t.sums.push_back(sum);

    // At least half of the slots stay empty, so that searches are short. If
    // there are too few, make twice as many and put every row in its new slot.
    if (2 * (size_t)rowsOf(t) > c.slots.size()) {
        std::vector<uint32_t> bigger(2 * c.slots.size(), EMPTY);
        c.slots.swap(bigger);
        for (uint32_t r = 0; r < rowsOf(t); r++) {
            c.slots[findSlot(c, &t.cells[(size_t)r * t.width])] = r;
        }
    }
    return true;
}

// Was enough of the sample merged to go on with all the rows?
bool sampleIsGood(const Collapser &sample, int64_t sampleRows) {
    return sampleRows - rowsOf(sample.table) >= MIN_SAMPLE_MERGED * sampleRows;
}

// For the last line of the program's output.
std::atomic<int> collapses{0};               // how many times we collapsed rows
std::atomic<int64_t> rowsBeforeCollapse{0};
std::atomic<int64_t> rowsAfterCollapse{0};

// Makes the finished table the one this thread works on. "before" is how many
// rows went in.
void useCollapsed(Worker &w, Collapser &c, int64_t before) {
    collapses++;
    rowsBeforeCollapse += before;
    rowsAfterCollapse += rowsOf(c.table);
    w.tableBytes = rowsOf(c.table) * collapsedRowBytes(c.table.width);
    w.table = std::make_shared<const Table>(std::move(c.table));
}

// Adds every step-th of our rows to c. Returns false if they are too many.
bool collapseRows(Collapser &c, const Table &t, const std::vector<uint32_t> &rows,
                  int start, int step) {
    uint16_t values[26];
    for (size_t i = 0; i < rows.size(); i += step) {
        uint32_t row = rows[i];
        for (int k = start; k < D; k++) {
            values[k - start] = valueOf(t, row, order[k]);
        }
        uint32_t count = t.collapsed ? t.counts[row] : 1;
        int64_t sum = t.collapsed ? t.sums[row] : t.measures[row];
        if (!collapseRow(c, values, count, sum)) {
            return false;
        }
    }
    return true;
}

// Replaces w.table and "rows" by a collapsed table with the same data, but only
// the dimensions from order[start] on. If it is not worth it, or there is no
// memory for it, changes nothing: collapsing is never needed for correctness.
void collapseInMemory(Worker &w, std::vector<uint32_t> &rows, int start) {
    const Table &t = *w.table;
    int64_t n = (int64_t)rows.size();
    if (collapseMode == NEVER || t.triedFrom == start) {
        return;
    }
    int64_t mostRows = spareMemory(w, (uint32_t)n) / collapsingRowBytes(D - start);
    if (collapseMode == AUTO) {
        // With one dimension left, sorting once is cheaper than collapsing.
        if (start == D - 1 || n < MIN_COLLAPSE_ROWS) {
            return;
        }
        Collapser sample;
        startCollapser(sample, start, std::max((int64_t)0, std::min(mostRows, n / SAMPLE_PART + 1)));
        if (!collapseRows(sample, t, rows, start, SAMPLE_PART) ||
            !sampleIsGood(sample, (n + SAMPLE_PART - 1) / SAMPLE_PART)) {
            return;
        }
        mostRows = std::min(mostRows, (int64_t)(n * MOST_LEFT));
    }
    mostRows = std::min(mostRows, n);
    if (mostRows < 1) {
        return;
    }
    Collapser c;
    startCollapser(c, start, mostRows);
    if (!collapseRows(c, t, rows, start, 1)) {
        return;
    }
    useCollapsed(w, c, n);
    rows.resize(rowsOf(*w.table));
    for (uint32_t r = 0; r < rows.size(); r++) {
        rows[r] = r;
    }
}

// ---------------------------------------------------------------------------
// Tasks: how the work is shared between the threads
//
// The tasks wait in one list. Each thread takes a task, does it, and takes the
// next one. If the list is empty, the thread is idle. A thread that is working
// notices this and gives away a part of its own work as a new task.
//
// Every task means the same thing: take some rows, and for each dimension from
// order[from] to order[to - 1], partition them by it and continue below it. The
// rows must contain all the rows of each group, or the counts would be wrong.
// ---------------------------------------------------------------------------
enum TaskKind {
    SPLIT,     // a table on disk that is too big: split it by order[from]
    LOAD,      // a table on disk that fits: load it and compute
    COMPUTE    // some rows of a table that is already in memory
};

struct Task {
    TaskKind kind;
    int from, to;
    int view;                                // the dimensions already fixed ...
    std::vector<uint16_t> outputRec;         // ... and their values
    double work;                             // estimate: rows times views
    // shared_ptr is a pointer that counts how many copies of it exist. The last
    // task to finish with a table frees it (and deletes its file, if on disk).
    std::shared_ptr<const DiskTable> disk;   // for SPLIT and LOAD
    std::shared_ptr<const Table> table;      // for COMPUTE
    std::vector<uint32_t> rows;              // for COMPUTE: the row numbers
};

// The order in which tasks are taken: COMPUTE first, then LOAD, then SPLIT, so
// that we finish what is in memory and on disk before we create more. Among the
// same kind the largest goes first, so that no large one is left for the end.
struct TaskOrder {
    bool operator()(const Task *a, const Task *b) const {    // is b before a?
        if (a->kind != b->kind) {
            return a->kind < b->kind;
        }
        return a->work < b->work;
    }
};

std::mutex taskLock;                 // protects the next three
std::priority_queue<Task *, std::vector<Task *>, TaskOrder> waiting;
int idle = 0;                        // threads that wait for a task
int unfinished = 0;                  // tasks that are waiting or being done
std::condition_variable taskChange;  // wakes the idle threads

// Idle threads for which there is no task yet: idle - waiting.size(). It is
// atomic, so that a working thread can check it often without taking the lock.
std::atomic<int> threadsWithoutWork{0};
std::atomic<int> partsGiven{0};      // how many times a thread gave work away

// Rows times views, for the dimensions order[from] to order[to - 1]. There are
// 2^(D - from) ways to continue from order[from] on, and 2^(D - to) of them use
// none of these dimensions. Pruning makes the real work smaller.
double estimateWork(int64_t rows, int from, int to) {
    return (double)rows * ((1 << (D - from)) - (1 << (D - to)));
}

// Puts a task in the list. The caller holds taskLock.
void addTaskLocked(Task *task) {
    waiting.push(task);
    unfinished++;
    threadsWithoutWork = idle - (int)waiting.size();
    taskChange.notify_one();
}

// Adds a task for a table on disk.
void addDiskTask(Worker &w, TaskKind kind, std::shared_ptr<const DiskTable> disk,
                 int from, int to, int view) {
    Task *task = new Task();
    task->kind = kind;
    task->from = from;
    task->to = to;
    task->view = view;
    task->outputRec = w.outputRec;
    task->work = estimateWork(disk->rows, from, to);
    task->disk = disk;
    std::lock_guard<std::mutex> guard(taskLock);
    addTaskLocked(task);
}

// Takes the next task. If there is none it waits, because a thread that is still
// working may add one. Returns NULL when all the work is finished.
Task *takeTask() {
    std::unique_lock<std::mutex> guard(taskLock);
    idle++;
    threadsWithoutWork = idle - (int)waiting.size();
    while (waiting.empty() && unfinished > 0) {
        taskChange.wait(guard);      // unlocks, sleeps until notified, locks again
    }
    idle--;
    Task *task = NULL;
    if (!waiting.empty()) {
        task = waiting.top();
        waiting.pop();
    }
    threadsWithoutWork = idle - (int)waiting.size();
    return task;
}

void finishTask(Task *task) {
    delete task;
    std::lock_guard<std::mutex> guard(taskLock);
    unfinished--;
    if (unfinished == 0) {
        taskChange.notify_all();     // nothing more will come: wake everyone
    }
}

// Gives n of our rows, for the dimensions order[from] to order[to - 1], to an
// idle thread. Returns false if no thread is idle or the work is too small; then
// we must do it ourselves. The row numbers are copied, so afterwards both
// threads can reorder their own. The table itself is only read, so it is shared.
bool giveAway(Worker &w, const uint32_t *rows, uint32_t n, int from, int to, int view) {
    if (threadsWithoutWork <= 0 || estimateWork(n, from, to) < MIN_SHARED_WORK) {
        return false;
    }
    std::lock_guard<std::mutex> guard(taskLock);
    if (threadsWithoutWork <= 0) {   // another thread was faster
        return false;
    }
    Task *task = new Task();
    task->kind = COMPUTE;
    task->from = from;
    task->to = to;
    task->view = view;
    task->outputRec = w.outputRec;
    task->work = estimateWork(n, from, to);
    task->table = w.table;
    task->rows.assign(rows, rows + n);
    addTaskLocked(task);
    partsGiven++;
    return true;
}

// ---------------------------------------------------------------------------
// The algorithm in memory (the paper calls this part BUC-Internal, 5.3)
// ---------------------------------------------------------------------------

// Writes the current record to this view and to every view that adds
// dimensions from order[start] on. They all have the same count and sum,
// because the partition has only one row (WriteAncestors, Figure 5, line 2).
// The count is 1, except for a collapsed row.
void writeAncestors(Worker &w, uint32_t count, int64_t sum, int start, int view) {
    writeRecord(w, view, count, sum);
    for (int i = start; i < D; i++) {
        writeAncestors(w, count, sum, i + 1, view | (1 << order[i]));
    }
}

void buc(Worker &w, const Table &t, uint32_t *rows, uint32_t n, int start, int view);

// The rows are sorted by dimension d, and we have finished those before position
// k. If a thread is idle, gives it about half of the rest, and returns how many
// rows are still ours. A group is never cut in two: it goes to one side whole.
uint32_t shareGroups(Worker &w, const Table &t, uint32_t *rows, uint32_t k,
                     uint32_t n, int i, int view) {
    if (threadsWithoutWork <= 0 || estimateWork(n - k, i, i + 1) < MIN_SHARED_WORK) {
        return n;
    }
    int d = order[i];
    // Start in the middle and go forward to where a group begins.
    uint32_t cut = k + (n - k) / 2;
    while (cut > k && cut < n && valueOf(t, rows[cut], d) == valueOf(t, rows[cut - 1], d)) {
        cut++;
    }
    if (cut == n) {
        // The last group covers the whole second half. Go back to its start.
        cut--;
        while (cut > k && valueOf(t, rows[cut], d) == valueOf(t, rows[cut - 1], d)) {
            cut--;
        }
    }
    if (cut > k && giveAway(w, rows + cut, n - cut, i, i + 1, view)) {
        return cut;
    }
    return n;
}

// How many rows of the fact table these n rows of a collapsed table stand for.
uint32_t countTuples(const Table &t, const uint32_t *rows, uint32_t n) {
    uint32_t count = 0;
    for (uint32_t i = 0; i < n; i++) {
        count += t.counts[rows[i]];
    }
    return count;
}

// The body of Figure 5's loop (lines 5 to 14), for the one dimension order[i]:
// partitions the rows by it and calls buc for each value that reaches minsup.
void partitionAndRecurse(Worker &w, const Table &t, uint32_t *rows, uint32_t n,
                         int i, int view) {
    int d = order[i];
    int newView = view | (1 << d);

    if (n < compareBelow[d]) {
        // Few rows: sort by comparing, then find where each value ends.
        sortRows(w, t, rows, n, d, true);
        uint32_t k = 0;
        while (k < n) {
            n = shareGroups(w, t, rows, k, n, i, view);
            uint16_t v = valueOf(t, rows[k], d);
            uint32_t c = 1;
            while (k + c < n && valueOf(t, rows[k + c], d) == v) {
                c++;
            }
            uint32_t tuples = t.collapsed ? countTuples(t, rows + k, c) : c;
            if (tuples >= minsup) {                      // line 10
                w.outputRec[d] = v;                      // line 11
                buc(w, t, rows + k, c, i + 1, newView);  // line 12
            }
            k += c;                                      // line 14
        }
    } else if (sortRows(w, t, rows, n, d, false)) {      // line 6
        const std::vector<uint32_t> &tuples = t.collapsed ? w.tuples[d] : w.counts[d];
        uint32_t k = 0;                                  // line 7
        for (int v = 0; v < card[d] && k < n; v++) {     // line 8
            uint32_t c = w.counts[d][v];                 // line 9
            if (c > 0 && tuples[v] >= minsup) {          // line 10: the pruning
                n = shareGroups(w, t, rows, k, n, i, view);
                w.outputRec[d] = (uint16_t)v;            // line 11
                buc(w, t, rows + k, c, i + 1, newView);  // line 12
            }
            k += c;                                      // line 14
        }
    }
    // Line 16 (back to ALL) is not needed: newView is used only in here, and
    // the caller's "view" still does not contain d.
}

// Figure 5's loop (line 4) for the dimensions order[from] to order[to - 1]. If a
// thread is idle, we keep only the first dimension and give away the others.
// That is about half of the work: order[from] is in half of the views left.
void partitionByEach(Worker &w, const Table &t, uint32_t *rows, uint32_t n,
                     int from, int to, int view) {
    for (int i = from; i < to; i++) {
        if (i + 1 < to && giveAway(w, rows, n, i + 1, to, view)) {
            to = i + 1;
        }
        partitionAndRecurse(w, t, rows, n, i, view);
    }
}

// BottomUpCube (Figure 5).
//   t         the table that the row numbers refer to
//   rows, n   the partition: n row numbers
//   start     which position of order[] to continue from ("dim" in the paper)
//   view      bitmask of the dimensions that are fixed in this partition
// The caller has already checked that they stand for at least minsup rows.
void buc(Worker &w, const Table &t, uint32_t *rows, uint32_t n, int start, int view) {
    // Line 2: one row needs no more partitioning.
    if (n == 1 && oneRowShortcut) {
        for (int i = start; i < D; i++) {
            w.outputRec[order[i]] = valueOf(t, rows[0], order[i]);
        }
        if (t.collapsed) {
            writeAncestors(w, t.counts[rows[0]], t.sums[rows[0]], start, view);
        } else {
            writeAncestors(w, 1, t.measures[rows[0]], start, view);
        }
        return;
    }

    // Line 1: aggregate. In a normal table the count is n.
    uint32_t count = 0;
    int64_t sum = 0;
    if (t.collapsed) {
        for (uint32_t i = 0; i < n; i++) {
            count += t.counts[rows[i]];
            sum += t.sums[rows[i]];
        }
    } else {
        count = n;
        for (uint32_t i = 0; i < n; i++) {
            sum += t.measures[rows[i]];
        }
    }

    // Line 3: write the result tuple.
    writeRecord(w, view, count, sum);

    // Line 4: add each remaining dimension in turn.
    partitionByEach(w, t, rows, n, start, D, view);
}

// Does a COMPUTE task, or a LOAD task after its table was loaded into w.table.
// The tuple of "view" itself has already been written.
// This is the paper's BUC-Dedup (5.4): the same loop as partitionByEach, but
// before each dimension it collapses the duplicates on that and the later ones.
// Each time there is one dimension less, so more rows become identical.
void computeRows(Worker &w, std::vector<uint32_t> &rows, int from, int to, int view) {
    std::vector<uint32_t> temp(rows.size());
    w.temp = temp.data();
    for (int i = from; i < to; i++) {
        // Give away first, so that the threads collapse at the same time.
        if (i + 1 < to && giveAway(w, rows.data(), (uint32_t)rows.size(), i + 1, to, view)) {
            to = i + 1;
        }
        collapseInMemory(w, rows, i);
        partitionAndRecurse(w, *w.table, rows.data(), (uint32_t)rows.size(), i, view);
    }
    w.temp = NULL;
}

// The row numbers of a whole table: 0, 1, ..., n - 1.
std::vector<uint32_t> allRows(const Table &t) {
    std::vector<uint32_t> rows(rowsOf(t));
    for (uint32_t r = 0; r < rows.size(); r++) {
        rows[r] = r;
    }
    return rows;
}

// ---------------------------------------------------------------------------
// The algorithm on disk (the paper calls this part BUC-External, 5.3)
//
// The rows on disk are never collapsed. We collapse them while loading them.
// ---------------------------------------------------------------------------

// Brings a table from disk to memory, with the dimensions from order[start] on.
Table loadTable(const DiskTable &disk, int start) {
    Table t;
    setColumns(t, start);
    t.triedFrom = start;                 // loadCollapsed was tried before this
    t.cells.resize(disk.rows * t.width);
    t.measures.resize(disk.rows);

    TableReader in;
    startReader(in, disk, dimsFrom(start), true);
    size_t row = 0;                      // where the current block starts
    while (readBlock(in)) {
        memcpy(&t.measures[row], in.measures.data(), 4 * (size_t)in.n);
        for (int k = 0; k < t.width; k++) {
            const uint16_t *column = in.column[k];
            for (uint32_t r = 0; r < in.n; r++) {
                t.cells[(row + r) * t.width + k] = column[r];
            }
        }
        row += in.n;
    }
    return t;
}

// Adds the rows of a table on disk to c, or only the first 1/part of each block.
// "read" becomes how many rows that was. Returns false if they are too many.
bool collapseFromDisk(Collapser &c, const DiskTable &disk, int start, int part,
                      int64_t &read) {
    TableReader in;
    startReader(in, disk, dimsFrom(start), true);
    in.part = part;
    uint16_t values[26];
    read = 0;
    while (readBlock(in)) {
        for (uint32_t r = 0; r < in.n; r++) {
            for (int k = 0; k < D - start; k++) {
                values[k] = in.column[k][r];
            }
            if (!collapseRow(c, values, 1, in.measures[r])) {
                closeReader(in);
                return false;
            }
        }
        read += in.n;
    }
    return true;
}

// Loads a table from disk into w.table and collapses it at the same time, so only
// the different rows have to fit in memory. Returns false, and loads nothing, if
// they do not fit or if it is not worth it.
bool loadCollapsed(Worker &w, const DiskTable &disk, int start) {
    if (collapseMode == NEVER) {
        return false;
    }
    int64_t mostRows = std::min(collapsedRowsThatFit(D - start), disk.rows);
    int64_t read;
    if (collapseMode == AUTO) {
        if (start == D - 1 || disk.rows < MIN_COLLAPSE_ROWS) {
            return false;
        }
        Collapser sample;
        startCollapser(sample, start, mostRows);
        if (!collapseFromDisk(sample, disk, start, SAMPLE_PART, read) ||
            !sampleIsGood(sample, read)) {
            return false;
        }
        mostRows = std::min(mostRows, (int64_t)(disk.rows * MOST_LEFT));
    }
    Collapser c;
    startCollapser(c, start, mostRows);
    if (!collapseFromDisk(c, disk, start, 1, read)) {
        return false;
    }
    useCollapsed(w, c, disk.rows);
    return true;
}

// A part of a table that was split by one dimension. It has the rows of one or
// more values of that dimension.
struct Piece {
    DiskTable table;
    bool tooBig = false;     // it has one value, and too many rows for the memory
    uint16_t value = 0;      // that value; used only if tooBig
};

// Splits a table by d = order[i] into pieces, reading it twice: once only the
// column of d, to count, and once to copy each row to its piece. Rows whose
// value has fewer than minsup rows are not copied (line 10: the pruning).
std::vector<Piece> splitTable(const DiskTable &disk, int i) {
    int d = order[i];
    splits++;

    // 1. Count how many rows have each value.
    std::vector<uint32_t> count(card[d], 0);
    TableReader counter;
    startReader(counter, disk, {d}, false);
    while (readBlock(counter)) {
        for (uint32_t r = 0; r < counter.n; r++) {
            count[counter.column[0][r]]++;
        }
    }

    // 2. Decide which piece each value goes to. We put values in the same piece
    //    until the next one does not fit.
    int64_t mostRows = rowsThatFit(D - i);
    std::vector<Piece> pieces;
    std::vector<int> pieceOf(card[d], -1);       // -1: not copied
    int open = -1;                               // the piece we are filling
    int64_t openRows = 0;
    for (int v = 0; v < card[d]; v++) {
        if (count[v] == 0 || count[v] < minsup) {
            continue;
        }
        if (count[v] > mostRows) {               // needs a piece of its own
            Piece p;
            p.tooBig = true;
            p.value = (uint16_t)v;
            pieceOf[v] = (int)pieces.size();
            pieces.push_back(p);
            continue;
        }
        if (open == -1 || openRows + count[v] > mostRows) {
            open = (int)pieces.size();
            openRows = 0;
            pieces.push_back(Piece());
        }
        pieceOf[v] = open;
        openRows += count[v];
    }
    if (pieces.empty()) {
        return pieces;                           // everything was pruned
    }

    // 3. Copy the rows. If a piece has only one value we do not store d.
    std::vector<TableWriter> out(pieces.size());
    uint32_t blockRows = chooseBlockRows(D - i, (int64_t)pieces.size());
    for (size_t p = 0; p < pieces.size(); p++) {
        startWriter(out[p], dimsFrom(pieces[p].tooBig ? i + 1 : i), blockRows);
    }
    TableReader in;
    std::vector<int> dims = dimsFrom(i);         // dims[0] is d
    startReader(in, disk, dims, true);
    std::vector<uint16_t> row(dims.size());
    while (readBlock(in)) {
        for (uint32_t r = 0; r < in.n; r++) {
            int p = pieceOf[in.column[0][r]];
            if (p == -1) {
                continue;
            }
            for (size_t k = 0; k < dims.size(); k++) {
                row[k] = in.column[k][r];
            }
            addRow(out[p], pieces[p].tooBig ? &row[1] : &row[0], in.measures[r]);
        }
    }
    for (size_t p = 0; p < pieces.size(); p++) {
        pieces[p].table = finishWriter(out[p]);
    }
    return pieces;                               // frees the writers' memory
}

// The last dimension: nothing comes after it, so instead of splitting the
// table we add up the count and the sum of each value in one read.
void aggregateLastDimension(Worker &w, const DiskTable &disk, int view) {
    int d = order[D - 1];
    std::vector<uint32_t> count(card[d], 0);
    std::vector<int64_t> sum(card[d], 0);
    TableReader in;
    startReader(in, disk, {d}, true);
    while (readBlock(in)) {
        for (uint32_t r = 0; r < in.n; r++) {
            count[in.column[0][r]]++;
            sum[in.column[0][r]] += in.measures[r];
        }
    }
    for (int v = 0; v < card[d]; v++) {
        if (count[v] > 0 && count[v] >= minsup) {
            w.outputRec[d] = (uint16_t)v;
            writeRecord(w, view | (1 << d), count[v], sum[v]);
        }
    }
}

// Makes a DiskTable that tasks can share. When the last one finishes with it,
// its file is deleted.
std::shared_ptr<const DiskTable> shareDiskTable(const DiskTable &disk) {
    return std::shared_ptr<const DiskTable>(new DiskTable(disk), [](const DiskTable *p) {
        remove(p->file.c_str());
        delete p;
    });
}

// Figure 5's loop (line 4) for a table on disk, for the dimensions from
// order[start] on. It only adds the tasks; the threads do them later.
void addDimensionTasks(Worker &w, std::shared_ptr<const DiskTable> disk, int start,
                       int view) {
    for (int i = start; i < D; i++) {
        // Other tasks do the dimensions before order[i], so we count only the
        // rest. As soon as they fit, everything left is one task in memory.
        // They may also fit only after collapsing. We cannot know that yet, so we
        // add the same task, and if it fails it calls splitInstead. For the last
        // dimension this is not needed: one read is enough (splitAndAddTasks).
        bool fits = disk->rows <= rowsThatFit(D - i);
        if (fits || (collapseMode != NEVER && i < D - 1)) {
            addDiskTask(w, LOAD, disk, i, D, view);
            return;
        }
        addDiskTask(w, SPLIT, disk, i, i + 1, view);
    }
}

// The dimensions from order[i] on do not fit in memory, not even collapsed.
// So split by order[i], and try again without it.
void splitInstead(Worker &w, std::shared_ptr<const DiskTable> disk, int i, int view) {
    addDiskTask(w, SPLIT, disk, i, i + 1, view);
    addDimensionTasks(w, disk, i + 1, view);
}

// The same job as buc, for a table on disk. "start" and "view" mean the same.
// The caller has already checked that the table has at least minsup rows.
void bucOnDisk(Worker &w, const DiskTable &table, int start, int view) {
    // Lines 1 and 3. The sum was added up while the table was being written.
    writeRecord(w, view, (uint32_t)table.rows, table.sum);
    addDimensionTasks(w, shareDiskTable(table), start, view);
}

// Does a SPLIT task: splits the table by order[i] and adds a task for each piece.
void splitAndAddTasks(Worker &w, const DiskTable &disk, int i, int view) {
    if (i == D - 1) {
        aggregateLastDimension(w, disk, view);
        return;
    }
    std::vector<Piece> pieces = splitTable(disk, i);
    for (const Piece &p : pieces) {
        if (p.tooBig) {
            // One value: fix it and split again by the next dimensions.
            w.outputRec[order[i]] = p.value;
            bucOnDisk(w, p.table, i + 1, view | (1 << order[i]));
        } else {
            // Only the views that start with order[i]. For the others we
            // need all the rows of the table together, not just a piece.
            addDiskTask(w, LOAD, shareDiskTable(p.table), i, i + 1, view);
        }
    }
}

// ---------------------------------------------------------------------------
// The program
// ---------------------------------------------------------------------------

// Decides the order of the dimensions: largest cardinality first, unless -order
// says something else.
void chooseOrder() {
    for (int d = 0; d < D; d++) {
        order.push_back(d);
    }
    if (orderMode == LARGEST) {
        std::stable_sort(order.begin(), order.end(), [](int a, int b) {
            return card[a] > card[b];
        });
    } else if (orderMode == SMALLEST) {
        std::stable_sort(order.begin(), order.end(), [](int a, int b) {
            return card[a] < card[b];
        });
    }
}

// Decides for each dimension with how many rows we start sorting by comparing.
void chooseSorts() {
    for (int d = 0; d < D; d++) {
        if (alwaysCount) {
            compareBelow.push_back(0);               // no n is below 0
        } else if (alwaysCompare) {
            compareBelow.push_back(UINT32_MAX);      // every n is below this
        } else {
            compareBelow.push_back((uint32_t)(card[d] / sortSwitch));
        }
    }
}

// Gives a worker the memory it needs, except for the rows.
void prepareWorker(Worker &w) {
    w.outputRec.resize(D);
    w.counts.resize(D);
    w.tuples.resize(D);
    for (int d = 0; d < D; d++) {
        w.counts[d].resize(card[d]);
        w.tuples[d].resize(card[d]);
    }
    w.position.resize(*std::max_element(card.begin(), card.end()));
    if (writeFiles) {
        w.buffers.resize(1 << D);
    }
}

// Does one task.
void doTask(Worker &w, Task &task) {
    w.outputRec = task.outputRec;
    w.tableBytes = 0;
    if (task.kind == SPLIT) {
        splitAndAddTasks(w, *task.disk, task.from, task.view);
    } else if (task.kind == LOAD) {
        if (!loadCollapsed(w, *task.disk, task.from)) {
            int width = D - task.from;
            if (task.disk->rows > rowsThatFit(width)) {
                splitInstead(w, task.disk, task.from, task.view);
                return;
            }
            w.table = std::make_shared<const Table>(loadTable(*task.disk, task.from));
            w.tableBytes = task.disk->rows * (2 * width + 4);
        }
        task.disk = NULL;        // we do not need the file any more
        std::vector<uint32_t> rows = allRows(*w.table);
        computeRows(w, rows, task.from, task.to, task.view);
    } else {
        w.table = std::move(task.table);     // move: the task lets go of it
        computeRows(w, task.rows, task.from, task.to, task.view);
    }
    w.table = NULL;              // if no other thread uses the table, frees it
}

// Writes what is left in a worker's buffers.
void flushAll(Worker &w) {
    for (size_t view = 0; view < w.buffers.size(); view++) {
        if (w.buffers[view].used > 0) {
            flushBuffer((int)view, w.buffers[view]);
        }
    }
}

std::atomic<long long> totalWritten{0};      // result tuples of all threads

// The sums of all threads for -parts.
std::mutex partsLock;                        // protects the next four
double totalSortSeconds = 0;
long long totalSorts = 0;
long long totalSortedRows = 0;
long long totalStoppedRows = 0;

// What each thread runs, from its start to its end.
void runThread() {
    Worker w;
    prepareWorker(w);
    Task *task;
    while ((task = takeTask()) != NULL) {
        doTask(w, *task);
        finishTask(task);
    }
    flushAll(w);
    totalWritten += w.written;
    std::lock_guard<std::mutex> guard(partsLock);
    totalSortSeconds += w.sortSeconds;
    totalSorts += w.sorts;
    totalSortedRows += w.sortedRows;
    totalStoppedRows += w.stoppedRows;
}

// Writes the tuple of "none" and adds the first tasks. The threads have not
// started yet, so this uses a worker of its own.
void addFirstTasks(bool fits, std::shared_ptr<const Table> table, const DiskTable &disk) {
    Worker w;
    prepareWorker(w);
    if (fits) {
        int64_t sum = 0;
        for (int x : table->measures) {
            sum += x;
        }
        writeRecord(w, 0, (uint32_t)table->measures.size(), sum);
        Task *task = new Task();     // one task: all the rows, all the dimensions
        task->kind = COMPUTE;
        task->from = 0;
        task->to = D;
        task->view = 0;
        task->outputRec = w.outputRec;
        task->work = estimateWork((int64_t)table->measures.size(), 0, D);
        task->table = table;
        task->rows = allRows(*table);
        addTaskLocked(task);         // no lock needed: there are no threads yet
    } else {
        bucOnDisk(w, disk, 0, 0);
    }
    flushAll(w);
    totalWritten += w.written;
}

// Reads one option, for example "-stop off". Returns false if there is no such
// option or if the value is wrong.
bool readOption(const std::string &name, const std::string &value) {
    int number = atoi(value.c_str());        // 0 if it is not a number
    if (name == "-t") {
        numThreads = number;                 // main checks it
        return true;
    }
    if (name == "-c") {
        collapseMode = value == "never" ? NEVER : value == "always" ? ALWAYS : AUTO;
        return value == "never" || value == "auto" || value == "always";
    }
    if (name == "-sort") {
        alwaysCount = (value == "counting");
        alwaysCompare = (value == "comparison");
        sortSwitch = number >= 1 ? number : 4;
        return alwaysCount || alwaysCompare || value == "mix" || number >= 1;
    }
    if (name == "-order") {
        orderMode = value == "smallest" ? SMALLEST : value == "file" ? FILE_ORDER : LARGEST;
        return value == "largest" || value == "smallest" || value == "file";
    }
    if (name == "-buffer") {
        maxBuffer = number;
        return number >= 1;
    }
    if (name == "-read") {
        useMmap = (value == "mmap");
        return value == "plain" || value == "mmap";
    }
    // The others are on or off.
    bool on = (value == "on");
    if (name == "-stop") {
        earlyStop = on;
    } else if (name == "-one") {
        oneRowShortcut = on;
    } else if (name == "-batch") {
        batchReads = on;
    } else if (name == "-parts") {
        timeParts = on;
    } else if (name == "-cold") {
        coldFiles = on;
    } else {
        return false;
    }
    return value == "on" || value == "off";
}

// sorts.cpp includes this whole file to time the same two sorts, and has its own main.
#ifndef WITHOUT_MAIN
int main(int argc, char **argv) {
    const char *program = argv[0];
    numThreads = DEFAULT_THREADS;
    if (numThreads == 0) {
        numThreads = std::max(1, (int)std::thread::hardware_concurrency());
    }
    // Options come in pairs, a name and a value. "-" alone is an output folder.
    while (argc >= 3 && argv[1][0] == '-' && argv[1][1] != '\0') {
        if (!readOption(argv[1], argv[2])) {
            fprintf(stderr, "Error: unknown option or value: %s %s\n", argv[1], argv[2]);
            return 1;
        }
        argc -= 2;               // skip these two, so the rest start at argv[1]
        argv += 2;
    }
    if (argc < 4 || argc > 6) {
        fprintf(stderr, "Usage: %s [-t threads] [-c never|auto|always] "
                "factfile minsup outdir [memoryMB] [maxRows]\n", program);
        fprintf(stderr, "Use - as outdir to count the results only\n");
        fprintf(stderr, "The switches for timing are explained at the top of buc.cpp\n");
        return 1;
    }
    if (numThreads < 1 || numThreads > 1024) {
        fprintf(stderr, "Error: threads must be 1 to 1024\n");
        return 1;
    }
    int threadsWanted = numThreads;
    long long m = atoll(argv[2]);
    if (m < 1 || m > UINT32_MAX) {
        fprintf(stderr, "Error: minsup must be at least 1\n");
        return 1;
    }
    minsup = (uint32_t)m;
    outDir = argv[3];
    writeFiles = (outDir != "-");
    if (argc >= 5) {
        memoryLimit = atoll(argv[4]) * MB;
    } else {
        memoryLimit = (int64_t)sysconf(_SC_PHYS_PAGES) * sysconf(_SC_PAGESIZE) / 2;
    }
    if (argc == 6) {
        maxRowsForTests = atoll(argv[5]);
    }
    if (memoryLimit < MB || maxRowsForTests < 0 || (argc == 6 && maxRowsForTests == 0)) {
        fprintf(stderr, "Error: memoryMB and maxRows must be at least 1\n");
        return 1;
    }

    double t0 = now();
    std::shared_ptr<Table> table = std::make_shared<Table>();
    DiskTable disk;
    bool fits = readTable(argv[1], *table, disk);
    double t1 = now();

    if (writeFiles) {
        createFiles();
    }
    chooseOrder();
    chooseSorts();
    long long N = fits ? (long long)table->measures.size() : disk.rows;
    if (fits) {
        sharedTableBytes = N * (2 * D + 4);
    }
    if (N >= minsup) {           // Figure 5 writes "none" without this check
        addFirstTasks(fits, table, disk);
    }

    if (numThreads == 1) {
        runThread();             // no new thread: main does all the tasks itself
    } else {
        // Start the threads and wait until all of them have finished.
        std::vector<std::thread> threads;
        for (int i = 0; i < numThreads; i++) {
            threads.push_back(std::thread(runThread));
        }
        for (std::thread &thread : threads) {
            thread.join();
        }
    }
    double t2 = now();

    printf("%lld rows, %d views, %lld result tuples\n", N, 1 << D,
           totalWritten.load());
    printf("read %.3f s, cube %.3f s\n", t1 - t0, t2 - t1);
    if (numThreads == 1) {
        printf("1 thread\n");
    } else {
        printf("%d threads, work given to an idle thread %d times\n", numThreads,
               partsGiven.load());
    }
    if (numThreads < threadsWanted) {
        printf("%d threads were asked for, but the memory limit is too small\n", threadsWanted);
    }
    if (fits) {
        printf("the table fit in memory\n");
    } else {
        printf("the table did not fit in memory: %d splits, %.1f MB of temporary files\n",
               splits.load(), tempBytes / (double)MB);
    }
    if (collapseMode == NEVER) {
        printf("duplicates were not collapsed\n");
    } else {
        printf("duplicates collapsed %d times: %lld rows became %lld\n", collapses.load(),
               (long long)rowsBeforeCollapse, (long long)rowsAfterCollapse);
    }
    if (timeParts) {
        printf("partitioning %.3f s: %lld sorts of %lld rows, %lld rows not moved\n",
               totalSortSeconds, totalSorts, totalSortedRows, totalStoppedRows);
    }
    return 0;
}
#endif
