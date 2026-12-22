// madras_odbc tests: writes three small .mdsi files, queries them through
// the ODBC driver manager and the built driver (no odbcinst.ini entry needed)
// and checks the answers.
//
//   test_odbc <driver library> <folder for the test files>
//
// sales.mdsi: id BIGINT 0 .. 9,999, item INT id % 50 (NULL every 97th),
//             price DOUBLE (id % 200) * 0.5, note TEXT "note_<id % 7>"
// items.mdsi: item INT 0 .. 49, name TEXT "item_<item>", kind TEXT "k<item % 4>"
// empty.mdsi: no bytes; other.mdsi: a line of text

#include <sys/stat.h>

#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include <sql.h>
#include <sqlext.h>

#include "madras/dv1/builder/mdsi_writer.hpp"

using namespace madras::dv1;

static const int SALES_ROWS = 10000, ITEM_ROWS = 50;
static int checks = 0, failures = 0;

static bool item_null(int id) { return id % 97 == 0; }

static void expect(bool holds, const std::string &what) {
    checks++;
    if (!holds) { failures++; printf("FAIL: %s\n", what.c_str()); }
}

static std::vector<db_string_t> strings_of(const std::vector<std::string> &texts) {
    std::vector<db_string_t> out;
    for (const std::string &text : texts) out.push_back(db_string_t(text.data(), (uint32_t) text.size()));
    return out;
}

static void write_files(const std::string &folder) {
    {
        mdsi_schema schema;
        schema.column_names = "sales,id,item,price,note";
        schema.types = "Ii.t";
        schema.encodings = "ppvp";
        schema.configs = "0000";
        mdsi_writer writer((folder + "/sales.mdsi").c_str(), schema, mdsi_writer_opts());
        std::vector<int64_t> ids(SALES_ROWS);
        std::vector<int32_t> items(SALES_ROWS);
        std::vector<double> prices(SALES_ROWS);
        std::vector<std::string> notes(SALES_ROWS);
        std::vector<uint64_t> valid((SALES_ROWS + 63) / 64, ~0ULL), item_valid(valid);
        for (int id = 0; id < SALES_ROWS; id++) {
            ids[id] = id; items[id] = id % ITEM_ROWS; prices[id] = (id % 200) * 0.5; notes[id] = "note_" + std::to_string(id % 7);
            if (item_null(id)) item_valid[id / 64] &= ~(1ULL << (id % 64));
        }
        const std::vector<db_string_t> texts = strings_of(notes);
        writer.append_column_data(0, ids.data(), valid.data(), SALES_ROWS);
        writer.append_column_data(1, items.data(), item_valid.data(), SALES_ROWS);
        writer.append_column_data(2, prices.data(), valid.data(), SALES_ROWS);
        writer.append_column_data(3, texts.data(), valid.data(), SALES_ROWS);
        writer.finish();
    }
    {
        mdsi_schema schema;
        schema.column_names = "items,item,name,kind";
        schema.types = "itt";
        schema.encodings = "ppp";
        schema.configs = "000";
        mdsi_writer writer((folder + "/items.mdsi").c_str(), schema, mdsi_writer_opts());
        std::vector<int32_t> items(ITEM_ROWS);
        std::vector<std::string> names(ITEM_ROWS), kinds(ITEM_ROWS);
        std::vector<uint64_t> valid(1, ~0ULL);
        for (int item = 0; item < ITEM_ROWS; item++) {
            items[item] = item; names[item] = "item_" + std::to_string(item); kinds[item] = "k" + std::to_string(item % 4);
        }
        const std::vector<db_string_t> name_texts = strings_of(names), kind_texts = strings_of(kinds);
        writer.append_column_data(0, items.data(), valid.data(), ITEM_ROWS);
        writer.append_column_data(1, name_texts.data(), valid.data(), ITEM_ROWS);
        writer.append_column_data(2, kind_texts.data(), valid.data(), ITEM_ROWS);
        writer.finish();
    }
    fclose(fopen((folder + "/empty.mdsi").c_str(), "wb"));
    FILE *file = fopen((folder + "/other.mdsi").c_str(), "wb");
    fputs("not a madras file", file);
    fclose(file);
}

typedef std::vector<std::vector<std::string>> rows_t;

class odbc_client {
    SQLHENV env = SQL_NULL_HENV;
    SQLHDBC conn = SQL_NULL_HDBC;
    SQLHSTMT stmt = SQL_NULL_HSTMT;
    bool open = false;

    std::string message_of(SQLSMALLINT type, SQLHANDLE handle) {
        SQLCHAR state[6], text[512];
        SQLINTEGER native;
        SQLSMALLINT len;
        return SQL_SUCCEEDED(SQLGetDiagRec(type, handle, 1, state, &native, text, sizeof(text), &len))
            ? std::string((const char *) text) : "no message";
    }
    rows_t fetch_all() {
        rows_t rows;
        SQLSMALLINT count = 0;
        SQLNumResultCols(stmt, &count);
        while (SQL_SUCCEEDED(SQLFetch(stmt))) {
            std::vector<std::string> row;
            for (SQLSMALLINT col = 1; col <= count; col++) {
                char text[256];
                SQLLEN len = 0;
                SQLGetData(stmt, (SQLUSMALLINT) col, SQL_C_CHAR, text, sizeof(text), &len);
                row.push_back(len == SQL_NULL_DATA ? "NULL" : text);
            }
            rows.push_back(row);
        }
        return rows;
    }

public:
    std::string error;

    explicit odbc_client(const std::string &conn_str) {
        SQLAllocHandle(SQL_HANDLE_ENV, SQL_NULL_HANDLE, &env);
        SQLSetEnvAttr(env, SQL_ATTR_ODBC_VERSION, (SQLPOINTER) SQL_OV_ODBC3, 0);
        SQLAllocHandle(SQL_HANDLE_DBC, env, &conn);
        open = SQL_SUCCEEDED(SQLDriverConnect(conn, NULL, (SQLCHAR *) conn_str.c_str(), SQL_NTS, NULL, 0, NULL, SQL_DRIVER_NOPROMPT));
        if (!open) error = message_of(SQL_HANDLE_DBC, conn);
    }
    ~odbc_client() {
        if (open) SQLDisconnect(conn);
        SQLFreeHandle(SQL_HANDLE_DBC, conn);
        SQLFreeHandle(SQL_HANDLE_ENV, env);
    }
    // the rows as text; error: why there are none
    rows_t query(const std::string &sql) {
        rows_t rows;
        error.clear();
        SQLAllocHandle(SQL_HANDLE_STMT, conn, &stmt);
        if (SQL_SUCCEEDED(SQLExecDirect(stmt, (SQLCHAR *) sql.c_str(), SQL_NTS))) rows = fetch_all();
        else error = message_of(SQL_HANDLE_STMT, stmt);
        SQLFreeHandle(SQL_HANDLE_STMT, stmt);
        return rows;
    }
    // sql prepared once, run with each value of its one parameter
    std::vector<rows_t> prepared(const std::string &sql, const std::vector<int64_t> &values) {
        std::vector<rows_t> all;
        SQLBIGINT param = 0;
        error.clear();
        SQLAllocHandle(SQL_HANDLE_STMT, conn, &stmt);
        if (!SQL_SUCCEEDED(SQLPrepare(stmt, (SQLCHAR *) sql.c_str(), SQL_NTS))) error = message_of(SQL_HANDLE_STMT, stmt);
        SQLBindParameter(stmt, 1, SQL_PARAM_INPUT, SQL_C_SBIGINT, SQL_BIGINT, 0, 0, &param, 0, NULL);
        for (int64_t value : values) {
            param = value;
            if (!error.empty()) break;
            if (!SQL_SUCCEEDED(SQLExecute(stmt))) { error = message_of(SQL_HANDLE_STMT, stmt); break; }
            all.push_back(fetch_all());
            SQLFreeStmt(stmt, SQL_CLOSE);
        }
        SQLFreeHandle(SQL_HANDLE_STMT, stmt);
        return all;
    }
    std::vector<std::string> tables() {
        std::vector<std::string> names;
        SQLAllocHandle(SQL_HANDLE_STMT, conn, &stmt);
        if (SQL_SUCCEEDED(SQLTables(stmt, NULL, 0, NULL, 0, NULL, 0, NULL, 0)))
            for (const std::vector<std::string> &row : fetch_all()) names.push_back(row[2]);
        SQLFreeHandle(SQL_HANDLE_STMT, stmt);
        return names;
    }
};

static void check(odbc_client &client, const std::string &sql, const rows_t &right) {
    const rows_t rows = client.query(sql);
    expect(client.error.empty() && rows == right, sql + (client.error.empty() ? "" : ": " + client.error));
}

static void test_one_table(odbc_client &client) {
    int nulls = 0, few = 0;
    for (int id = 0; id < SALES_ROWS; id++) { nulls += item_null(id); few += !item_null(id) && id % ITEM_ROWS < 5 && id % 200 >= 190; }
    check(client, "SELECT COUNT(*), COUNT(item) FROM sales;", {{std::to_string(SALES_ROWS), std::to_string(SALES_ROWS - nulls)}});
    check(client, "SELECT COUNT(*) FROM sales WHERE item < 5 AND price >= 95", {{std::to_string(few)}});
    check(client, "SELECT id, item, note FROM sales WHERE id IN (97, 98) ORDER BY id", {{"97", "NULL", "note_6"}, {"98", "48", "note_0"}});
    expect(client.query("SELECT nosuch FROM sales").empty() && client.error.find("nosuch") != std::string::npos, "an unknown column is named: " + client.error);
}

static void test_joins(odbc_client &client) {
    std::map<std::string, int> counts;
    int joined = 0;
    for (int id = 0; id < SALES_ROWS; id++)
        if (!item_null(id)) { counts["k" + std::to_string(id % ITEM_ROWS % 4)]++; joined++; }
    rows_t by_kind;
    for (const auto &one : counts) by_kind.push_back({one.first, std::to_string(one.second)});
    check(client, "SELECT COUNT(*) FROM sales s, items i WHERE s.item = i.item", {{std::to_string(joined)}});
    check(client, "SELECT i.kind, COUNT(*) FROM sales s JOIN items i ON s.item = i.item GROUP BY i.kind ORDER BY i.kind", by_kind);
    const std::string sql = "SELECT i.name FROM sales s JOIN items i ON s.item = i.item WHERE s.id = ?";
    const std::vector<rows_t> each = client.prepared(sql, {3, 97, 149});
    expect(each == std::vector<rows_t>({{{"item_3"}}, {}, {{"item_49"}}}), "a prepared join: " + client.error);
    expect(client.query("SELECT COUNT(*) FROM sales s, nosuch n WHERE s.id = n.id").empty() && client.error.find("no table nosuch") != std::string::npos,
           "a join to an unknown table: " + client.error);
    for (const std::string name : {"empty", "other"})
        expect(client.query("SELECT COUNT(*) FROM sales s, " + name + " o WHERE s.id = o.id").empty()
               && client.error.find("is not a madras file") != std::string::npos, "a join to a file of no table: " + client.error);
    check(client, "SELECT COUNT(*) FROM items", {{std::to_string(ITEM_ROWS)}});
}

int main(int argc, char **argv) {
    if (argc < 3) { printf("usage: test_odbc <driver library> <folder>\n"); return 2; }
    const std::string folder = argv[2], driver = std::string("DRIVER=") + argv[1] + ";";
    mkdir(folder.c_str(), 0755);
    write_files(folder);
    for (const char *mmap : {"MMAP=1;", "MMAP=0;"}) {
        odbc_client client(driver + "DBQ=" + folder + "/sales.mdsi;" + mmap);
        expect(client.error.empty(), "connect: " + client.error);
        expect(client.tables() == std::vector<std::string>({"sales"}), "the connected table is listed");
        test_one_table(client);
        test_joins(client);
    }
    {
        odbc_client client(driver + "DBQ=" + folder + "/sales.mdsi;TABLE=orders;");
        check(client, "SELECT COUNT(*) FROM orders o, items i WHERE o.item = i.item AND i.item = 3", {{std::to_string([] {
            int count = 0;
            for (int id = 3; id < SALES_ROWS; id += ITEM_ROWS) count += !item_null(id);
            return count;
        }())}});
    }
    {
        odbc_client client(driver + "DBQ=" + folder + "/nosuch.mdsi;");
        expect(!client.error.empty(), "a missing file is an error");
    }
    printf("%d of %d checks passed\n", checks - failures, checks);
    return failures == 0 ? 0 : 1;
}
