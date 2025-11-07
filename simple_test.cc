#include <iostream>
#include "leveldb/db.h"
#include "leveldb/options.h"

int main() {
    // Test with heat statistics disabled
    leveldb::Options options;
    options.create_if_missing = true;
    options.enable_heat_statistics = false;  // Disable to isolate issue

    system("rm -rf /tmp/simple_test_db");

    leveldb::DB* db;
    leveldb::Status status = leveldb::DB::Open(options, "/tmp/simple_test_db", &db);

    if (!status.ok()) {
        std::cout << "Failed to open database: " << status.ToString() << std::endl;
        return 1;
    }

    std::cout << "Test 1: Simple Put and Get" << std::endl;
    status = db->Put(leveldb::WriteOptions(), "a", "va");
    std::cout << "Put('a', 'va'): " << status.ToString() << std::endl;

    std::string value;
    status = db->Get(leveldb::ReadOptions(), "a", &value);
    std::cout << "Get('a'): " << status.ToString();
    if (status.ok()) {
        std::cout << " => " << value << std::endl;
    } else {
        std::cout << std::endl;
    }

    std::cout << "\nTest 2: After CompactRange" << std::endl;
    db->CompactRange(nullptr, nullptr);
    std::cout << "CompactRange completed" << std::endl;

    value.clear();
    status = db->Get(leveldb::ReadOptions(), "a", &value);
    std::cout << "Get('a'): " << status.ToString();
    if (status.ok()) {
        std::cout << " => " << value << std::endl;
    } else {
        std::cout << std::endl;
    }

    delete db;

    std::cout << "\nTest 3: Reopen database" << std::endl;
    status = leveldb::DB::Open(options, "/tmp/simple_test_db", &db);
    if (!status.ok()) {
        std::cout << "Failed to reopen: " << status.ToString() << std::endl;
        return 1;
    }

    value.clear();
    status = db->Get(leveldb::ReadOptions(), "a", &value);
    std::cout << "Get('a'): " << status.ToString();
    if (status.ok()) {
        std::cout << " => " << value << std::endl;
    } else {
        std::cout << std::endl;
    }

    delete db;
    return status.ok() ? 0 : 1;
}
