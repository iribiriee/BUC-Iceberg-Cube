// buc.cpp - computes the iceberg cube with the BUC algorithm. Works also when
// the fact table and the results do not fit in memory.
//
// Usage: ./buc factfile minsup outdir [memoryMB] [maxRows]
//   outdir    the folder for the views, or - to count the results only
//   memoryMB  the most memory to use (default: half of the computer's memory)
//   maxRows   the most rows to keep in memory at once. Only for tests: it makes
//             a small table take the same path as one that does not fit.
//
// Output: one binary file per view in outdir (none, A, B, AB, ...).
// Each record is: the view's dimension values (2 bytes each, in letter order),
// then the count (4 bytes), then the sum (8 bytes). ./printview shows it as text.
//
// If the table does not fit, temporary files go to a folder buc_tmp_XXXXXX in
// the current folder. It is deleted at the end.
//
// "Figure 5" and "5.3" in the comments refer to the paper
// (Beyer and Ramakrishnan, SIGMOD 1999).

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <vector>

const int MAX_BUFFER = 16 * 1024;          // most bytes collected per view
const int MAX_BLOCK_ROWS = 64 * 1024;      // most rows in one block on disk
const int64_t MB = 1024 * 1024;
const int64_t PROGRAM_MEMORY = 4 * MB;     // roughly, the program and its libraries

// ---------------------------------------------------------------------------
// Shared data. It is filled in before BUC starts and only read after that.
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
int bufferSize;                  // bytes collected per view before writing

// A table, or a piece of one, in memory.
struct Table {
    int width = 0;                   // how many dimensions it holds
    std::vector<int> column;         // dimension d is in column[d]
    std::vector<uint16_t> cells;     // column c of row r is cells[r * width + c]
    std::vector<int> measures;       // the measure of row r is measures[r]
};

// ---------------------------------------------------------------------------
// Data that changes while BUC runs. It is in a struct, and not global, so that
// later each thread can have its own Worker.
// ---------------------------------------------------------------------------
struct Buffer {
    std::vector<char> bytes;     // empty until the view gets its first record
    int used = 0;                // how many bytes are filled
};

struct Worker {
    std::vector<uint16_t> outputRec;             // current value of each dimension
    std::vector<std::vector<uint32_t>> counts;   // counts[d][v]: rows with value v
    std::vector<uint32_t> position;              // used only inside countingSort
    uint32_t *temp = NULL;                       // used only inside countingSort
    std::vector<Buffer> buffers;                 // one for each view
    long long written = 0;                       // result tuples so far
};

// ---------------------------------------------------------------------------
// Dividing the memory
//
//   memoryLimit = the program + one output buffer per view + counters
//                 + tableMemory()
//
// tableMemory() is what is left for rows. An eighth of it is for the block that
// is being read from disk, and the rest is for the rows.
// ---------------------------------------------------------------------------

// The output buffers get at most a quarter of the memory. There are 2^D of
// them, so they must become smaller when D is large.
void chooseBufferSize() {
    int64_t size = memoryLimit / 4 / (1 << D);
    int64_t largestRecord = 2 * D + 4 + 8;
    size = std::min(size, (int64_t)MAX_BUFFER);
    bufferSize = (int)std::max(size, largestRecord);
}

int64_t tableMemory() {
    int64_t fixed = PROGRAM_MEMORY;
    if (writeFiles) {
        // 16 is what malloc itself needs for each buffer.
        fixed += (int64_t)(1 << D) * (bufferSize + (int64_t)sizeof(Buffer) + 16);
    }
    int largest = 0;
    for (int c : card) {
        fixed += 4 * (int64_t)c;             // Worker.counts
        largest = std::max(largest, c);
    }
    fixed += 4 * (int64_t)largest;           // Worker.position
    if (memoryLimit < fixed + MB) {
        fprintf(stderr, "Error: this table needs a memory limit of at least %lld MB\n",
                (long long)(fixed / MB + 2));
        exit(1);
    }
    return memoryLimit - fixed;
}

// How many rows with this many dimensions we can process in memory.
// Each needs 2 bytes per dimension, 4 for the measure, and 4 + 4 for its row
// number in "rows" and in "temp".
int64_t rowsThatFit(int width) {
    int64_t rows = tableMemory() / 8 * 7 / (2 * width + 12);
    if (maxRowsForTests > 0) {
        rows = std::min(rows, maxRowsForTests);
    }
    return rows;
}

// How many rows to collect before writing them to disk as one block, when
// this many files are being written at the same time.
uint32_t chooseBlockRows(int width, int64_t files) {
    int64_t rowBytes = 2 * width + 4;
    int64_t rows = std::min(tableMemory() / 8, tableMemory() / 2 / files) / rowBytes;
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

std::string tempDir = "";        // empty until we need it
int tempFiles = 0;               // how many we have created; they are named 0, 1, ...
int64_t tempBytes = 0;           // how much we have written to them
int splits = 0;                  // how many times we split a table

// Runs when the program ends, also after an error.
void deleteTempFiles() {
    for (int i = 0; i < tempFiles; i++) {
        remove((tempDir + "/" + std::to_string(i)).c_str());   // may be gone already
    }
    rmdir(tempDir.c_str());
}

std::string newTempFile() {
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
        exit(1);
    }
    size_t width = out.table.dims.size();
    size_t done = fwrite(out.measures.data(), 4, out.used, f);
    for (size_t k = 0; k < width; k++) {
        done += fwrite(&out.cells[k * out.table.blockRows], 2, out.used, f);
    }
    if (fclose(f) != 0 || done != out.used * (width + 1)) {
        fprintf(stderr, "Error: could not write all of %s (is the disk full?)\n", name);
        exit(1);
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

// Writes the last block and returns the finished table.
DiskTable finishWriter(TableWriter &out) {
    if (out.used > 0) {
        writeBlock(out);
    }
    return out.table;
}

// Reads a DiskTable block by block, only the columns we ask for.
struct TableReader {
    const DiskTable *table;
    int file;
    bool wantMeasures;
    std::vector<int> wanted;         // the dimensions to read
    std::vector<int> place;          // wanted[k] is column place[k] of the file
    int64_t rowsBefore = 0;          // rows in the blocks we have already read
    // The current block:
    uint32_t n = 0;                  // its rows
    std::vector<int> measures;
    std::vector<uint16_t> cells;     // wanted[k] of row r is cells[k * blockRows + r]
};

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
    in.cells.resize(table.blockRows * wanted.size());
    if (wantMeasures) {
        in.measures.resize(table.blockRows);
    }
    in.file = open(table.file.c_str(), O_RDONLY);
    if (in.file < 0) {
        perror(table.file.c_str());
        exit(1);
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
            exit(1);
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
        close(in.file);
        return false;
    }
    int64_t blockStart = in.rowsBefore * (int64_t)(2 * t.dims.size() + 4);
    in.n = (uint32_t)std::min((int64_t)t.blockRows, t.rows - in.rowsBefore);
    if (in.wantMeasures) {
        readAt(in.file, in.measures.data(), 4 * (size_t)in.n, blockStart);
    }
    for (size_t k = 0; k < in.wanted.size(); k++) {
        // Before this column there are 4 bytes per row of measures and 2 bytes
        // per row for every column in front of it.
        int64_t offset = blockStart + (int64_t)in.n * (4 + 2 * in.place[k]);
        readAt(in.file, &in.cells[k * t.blockRows], 2 * (size_t)in.n, offset);
    }
    in.rowsBefore += in.n;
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
    chooseBufferSize();
    int64_t mostRows = rowsThatFit(D);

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
    if (!onDisk && rows > rowsThatFit(D)) {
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

// Adds a buffer's bytes to the end of its view's file and empties the buffer.
// The file is open only during this call, so we never have 2^D files open.
void flushBuffer(int view, Buffer &b) {
    std::string name = viewFile(view);
    FILE *out = fopen(name.c_str(), "ab");
    if (out == NULL) {
        perror(name.c_str());
        exit(1);
    }
    size_t done = fwrite(b.bytes.data(), 1, b.used, out);
    if (fclose(out) != 0 || done != (size_t)b.used) {
        fprintf(stderr, "Error: could not write all of %s\n", name.c_str());
        exit(1);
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

// CountingSort (Figure 5, line 6). Sorts the n row numbers by dimension d and
// leaves the size of each partition in w.counts[d].
// Returns false, without sorting, if every partition is smaller than minsup.
bool countingSort(Worker &w, const Table &t, uint32_t *rows, uint32_t n, int d) {
    std::vector<uint32_t> &count = w.counts[d];

    // 1. Count how many rows have each value.
    std::fill(count.begin(), count.end(), 0);
    for (uint32_t i = 0; i < n; i++) {
        count[valueOf(t, rows[i], d)]++;
    }

    // 2. Find where each value's partition starts.
    uint32_t start = 0;
    uint32_t largest = 0;
    for (int v = 0; v < card[d]; v++) {
        w.position[v] = start;
        start += count[v];
        largest = std::max(largest, count[v]);
    }
    if (largest < minsup) {
        return false;
    }

    // 3. Put each row number in the next free place of its partition. "to" is
    //    there so that position[v] is read and written only once per row. This
    //    loop takes a large part of the time, and it is measurably faster so.
    uint32_t *temp = w.temp;
    uint32_t *position = w.position.data();
    for (uint32_t i = 0; i < n; i++) {
        uint32_t row = rows[i];
        uint16_t v = valueOf(t, row, d);
        uint32_t to = position[v];
        position[v] = to + 1;
        temp[to] = row;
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

// ---------------------------------------------------------------------------
// The algorithm in memory (the paper calls this part BUC-Internal, 5.3)
// ---------------------------------------------------------------------------

// Writes the current record to this view and to every view that adds
// dimensions from order[start] on. They all have the same count and sum,
// because the partition has only one row (WriteAncestors, Figure 5, line 2).
void writeAncestors(Worker &w, int64_t sum, int start, int view) {
    writeRecord(w, view, 1, sum);
    for (int i = start; i < D; i++) {
        writeAncestors(w, sum, i + 1, view | (1 << order[i]));
    }
}

void buc(Worker &w, const Table &t, uint32_t *rows, uint32_t n, int start, int view);

// The body of Figure 5's loop (lines 5 to 14), for the one dimension order[i]:
// partitions the rows by it and calls buc for each value that reaches minsup.
void partitionAndRecurse(Worker &w, const Table &t, uint32_t *rows, uint32_t n,
                         int i, int view) {
    int d = order[i];
    int newView = view | (1 << d);

    if (n < (uint32_t)card[d] / 4) {
        // Few rows: sort by comparing, then find where each value ends.
        comparisonSort(t, rows, n, d);
        uint32_t k = 0;
        while (k < n) {
            uint16_t v = valueOf(t, rows[k], d);
            uint32_t c = 1;
            while (k + c < n && valueOf(t, rows[k + c], d) == v) {
                c++;
            }
            if (c >= minsup) {                           // line 10
                w.outputRec[d] = v;                      // line 11
                buc(w, t, rows + k, c, i + 1, newView);  // line 12
            }
            k += c;                                      // line 14
        }
    } else if (countingSort(w, t, rows, n, d)) {         // line 6
        uint32_t k = 0;                                  // line 7
        for (int v = 0; v < card[d]; v++) {              // line 8
            uint32_t c = w.counts[d][v];                 // line 9
            if (c > 0 && c >= minsup) {                  // line 10: the pruning
                w.outputRec[d] = (uint16_t)v;            // line 11
                buc(w, t, rows + k, c, i + 1, newView);  // line 12
            }
            k += c;                                      // line 14
        }
    }
    // Line 16 (back to ALL) is not needed: newView is used only in here, and
    // the caller's "view" still does not contain d.
}

// BottomUpCube (Figure 5).
//   t         the table that the row numbers refer to
//   rows, n   the partition: n row numbers
//   start     which position of order[] to continue from ("dim" in the paper)
//   view      bitmask of the dimensions that are fixed in this partition
// The caller has already checked that n >= minsup.
void buc(Worker &w, const Table &t, uint32_t *rows, uint32_t n, int start, int view) {
    // Line 2: one row needs no more partitioning.
    if (n == 1) {
        for (int i = start; i < D; i++) {
            w.outputRec[order[i]] = valueOf(t, rows[0], order[i]);
        }
        writeAncestors(w, t.measures[rows[0]], start, view);
        return;
    }

    // Line 1: aggregate. The count is n, so only the sum needs a loop.
    int64_t sum = 0;
    for (uint32_t i = 0; i < n; i++) {
        sum += t.measures[rows[i]];
    }

    // Line 3: write the result tuple.
    writeRecord(w, view, n, sum);

    // Line 4: add each remaining dimension in turn.
    for (int i = start; i < D; i++) {
        partitionAndRecurse(w, t, rows, n, i, view);
    }
}

// Partitions a whole table by order[from], then by order[from + 1], and so on
// up to order[to - 1]. The tuple of "view" itself has already been written.
void bucInMemory(Worker &w, const Table &t, int from, int to, int view) {
    uint32_t n = (uint32_t)t.measures.size();
    std::vector<uint32_t> rows(n);       // the row numbers 0, 1, ..., n - 1
    std::vector<uint32_t> temp(n);
    for (uint32_t r = 0; r < n; r++) {
        rows[r] = r;
    }
    w.temp = temp.data();
    for (int i = from; i < to; i++) {
        partitionAndRecurse(w, t, rows.data(), n, i, view);
    }
    w.temp = NULL;
}

// ---------------------------------------------------------------------------
// The algorithm on disk (the paper calls this part BUC-External, 5.3)
// ---------------------------------------------------------------------------

// The dimensions order[start], ..., order[D - 1].
std::vector<int> dimsFrom(int start) {
    return std::vector<int>(order.begin() + start, order.end());
}

// Brings a table from disk to memory, with the dimensions from order[start] on.
Table loadTable(const DiskTable &disk, int start) {
    Table t;
    std::vector<int> dims = dimsFrom(start);
    t.width = (int)dims.size();
    t.column.assign(D, -1);              // -1: not in this table
    for (int k = 0; k < t.width; k++) {
        t.column[dims[k]] = k;
    }
    t.cells.resize(disk.rows * t.width);
    t.measures.resize(disk.rows);

    TableReader in;
    startReader(in, disk, dims, true);
    size_t row = 0;                      // where the current block starts
    while (readBlock(in)) {
        memcpy(&t.measures[row], in.measures.data(), 4 * (size_t)in.n);
        for (int k = 0; k < t.width; k++) {
            const uint16_t *column = &in.cells[(size_t)k * disk.blockRows];
            for (uint32_t r = 0; r < in.n; r++) {
                t.cells[(row + r) * t.width + k] = column[r];
            }
        }
        row += in.n;
    }
    return t;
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
            count[counter.cells[r]]++;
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
            int p = pieceOf[in.cells[r]];
            if (p == -1) {
                continue;
            }
            for (size_t k = 0; k < dims.size(); k++) {
                row[k] = in.cells[k * disk.blockRows + r];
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
            count[in.cells[r]]++;
            sum[in.cells[r]] += in.measures[r];
        }
    }
    for (int v = 0; v < card[d]; v++) {
        if (count[v] > 0 && count[v] >= minsup) {
            w.outputRec[d] = (uint16_t)v;
            writeRecord(w, view | (1 << d), count[v], sum[v]);
        }
    }
}

// The same job as buc, for a table on disk. "start" and "view" mean the same.
// The caller has already checked that the table has at least minsup rows.
void bucOnDisk(Worker &w, const DiskTable &disk, int start, int view) {
    // Lines 1 and 3. The sum was added up while the table was being written.
    writeRecord(w, view, (uint32_t)disk.rows, disk.sum);

    // Line 4: add each remaining dimension in turn.
    for (int i = start; i < D; i++) {
        // The dimensions before order[i] are finished, so we count only the
        // rest. As soon as they fit, everything left is done in memory.
        if (disk.rows <= rowsThatFit(D - i)) {
            Table t = loadTable(disk, i);
            bucInMemory(w, t, i, D, view);
            return;
        }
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
                Table t = loadTable(p.table, i);
                bucInMemory(w, t, i, i + 1, view);
            }
            remove(p.table.file.c_str());
        }
    }
}

// ---------------------------------------------------------------------------
// The program
// ---------------------------------------------------------------------------

// Decides the order of the dimensions: largest cardinality first.
void chooseOrder() {
    for (int d = 0; d < D; d++) {
        order.push_back(d);
    }
    std::stable_sort(order.begin(), order.end(), [](int a, int b) {
        return card[a] > card[b];
    });
}

// Gives a worker the memory it needs, except for the rows.
void prepareWorker(Worker &w) {
    w.outputRec.resize(D);
    w.counts.resize(D);
    for (int d = 0; d < D; d++) {
        w.counts[d].resize(card[d]);
    }
    w.position.resize(*std::max_element(card.begin(), card.end()));
    if (writeFiles) {
        w.buffers.resize(1 << D);
    }
}

double now() {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

int main(int argc, char **argv) {
    if (argc < 4 || argc > 6) {
        fprintf(stderr, "Usage: %s factfile minsup outdir [memoryMB] [maxRows]\n", argv[0]);
        fprintf(stderr, "Use - as outdir to count the results only\n");
        return 1;
    }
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
    Table table;
    DiskTable disk;
    bool fits = readTable(argv[1], table, disk);
    double t1 = now();

    if (writeFiles) {
        createFiles();
    }
    chooseOrder();
    Worker w;
    prepareWorker(w);

    // Figure 5 writes "none" without checking minsup. This is the check.
    long long N = fits ? (long long)table.measures.size() : disk.rows;
    if (N >= minsup) {
        if (fits) {
            int64_t sum = 0;
            for (int x : table.measures) {
                sum += x;
            }
            writeRecord(w, 0, (uint32_t)N, sum);
            bucInMemory(w, table, 0, D, 0);
        } else {
            bucOnDisk(w, disk, 0, 0);
        }
    }

    // Write what is left in the buffers.
    for (size_t view = 0; view < w.buffers.size(); view++) {
        if (w.buffers[view].used > 0) {
            flushBuffer((int)view, w.buffers[view]);
        }
    }
    double t2 = now();

    printf("%lld rows, %d views, %lld result tuples\n", N, 1 << D, w.written);
    printf("read %.3f s, cube %.3f s\n", t1 - t0, t2 - t1);
    if (fits) {
        printf("the table fit in memory\n");
    } else {
        printf("the table did not fit in memory: %d splits, %.1f MB of temporary files\n",
               splits, tempBytes / (double)MB);
    }
    return 0;
}
