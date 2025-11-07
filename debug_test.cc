#include <iostream>
#include "leveldb/db.h"
#include "leveldb/options.h"

int main() {
    std::cout << "=== Debug Test: Simple Put/Compact/Get ===" << std::endl;

    system("rm -rf /tmp/debug_test_db");

    leveldb::Options options;
    options.create_if_missing = true;
    options.enable_heat_statistics = false;

    leveldb::DB* db;
    leveldb::Status status = leveldb::DB::Open(options, "/tmp/debug_test_db", &db);

    if (!status.ok()) {
        std::cout << "Failed to open database: " << status.ToString() << std::endl;
        return 1;
    }
    std::cout << "✓ Database opened" << std::endl;

    // Exactly replicate the failing test
    status = db->Put(leveldb::WriteOptions(), "a", "va");
    std::cout << "Put('a', 'va'): " << status.ToString() << std::endl;

    // Compact range ["a", "b")
    leveldb::Slice start("a");
    leveldb::Slice limit("b");
    db->CompactRange(&start, &limit);
    std::cout << "CompactRange('a', 'b') completed" << std::endl;

    // Try to get "a"
    std::string value;
    status = db->Get(leveldb::ReadOptions(), "a", &value);
    std::cout << "Get('a'): " << status.ToString();
    if (status.ok()) {
        std::cout << " => " << value << std::endl;
        std::cout << "✓ TEST PASSED" << std::endl;
    } else {
        std::cout << std::endl;
        std::cout << "✗ TEST FAILED" << std::endl;
    }

    delete db;
    return status.ok() ? 0 : 1;
}
