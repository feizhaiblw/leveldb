#include <iostream>
#include "leveldb/db.h"

int main() {
    // Try to open the YCSB database
    leveldb::DB* db;
    leveldb::Options options;
    options.create_if_missing = false;

    leveldb::Status s = leveldb::DB::Open(options, "/tmp/ycsb-leveldb", &db);

    if (!s.ok()) {
        std::cerr << "Failed to open database: " << s.ToString() << std::endl;
        return 1;
    }

    std::cout << "Database opened successfully" << std::endl;

    // Iterate through first 10 keys
    leveldb::Iterator* it = db->NewIterator(leveldb::ReadOptions());
    int count = 0;
    for (it->SeekToFirst(); it->Valid() && count < 10; it->Next()) {
        std::cout << "Key: " << it->key().ToString() << std::endl;
        count++;
    }

    if (!it->status().ok()) {
        std::cerr << "Iterator error: " << it->status().ToString() << std::endl;
    } else {
        std::cout << "Successfully iterated " << count << " keys" << std::endl;
    }

    delete it;

    // Now try to read one of those keys with Get
    if (count > 0) {
        it = db->NewIterator(leveldb::ReadOptions());
        it->SeekToFirst();
        std::string test_key = it->key().ToString();
        delete it;

        std::string value;
        s = db->Get(leveldb::ReadOptions(), test_key, &value);

        if (s.ok()) {
            std::cout << "Successfully read key '" << test_key << "', value size: " << value.size() << std::endl;
        } else {
            std::cerr << "Failed to read key '" << test_key << "': " << s.ToString() << std::endl;
        }
    }

    delete db;
    return 0;
}
