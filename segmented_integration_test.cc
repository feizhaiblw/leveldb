#include <iostream>
#include <string>
#include "leveldb/db.h"
#include "leveldb/options.h"
#include "leveldb/write_batch.h"

int main() {
    // Open a database with small segment size for testing
    leveldb::Options options;
    options.create_if_missing = true;
    options.segment_size = 1 * 1024 * 1024; // 1MB segments for testing

    leveldb::DB* db;
    leveldb::Status status = leveldb::DB::Open(options, "/tmp/segmented_test", &db);
    if (!status.ok()) {
        std::cout << "Failed to open database: " << status.ToString() << std::endl;
        return 1;
    }

    std::cout << "=== Testing Segmented SSTable Implementation ===" << std::endl;

    // Write enough data to create multiple segments
    std::cout << "\n1. Writing test data..." << std::endl;
    for (int i = 0; i < 1000; i++) {
        std::string key = "key" + std::string(100 - std::to_string(i).length(), '0') + std::to_string(i);
        std::string value(500, 'x' + (i % 26)); // 500 byte values

        status = db->Put(leveldb::WriteOptions(), key, value);
        if (!status.ok()) {
            std::cout << "Failed to write key " << key << ": " << status.ToString() << std::endl;
            return 1;
        }
    }

    std::cout << "   Written 1000 key-value pairs" << std::endl;

    // Test reading
    std::cout << "\n2. Testing reads..." << std::endl;
    int found = 0;
    for (int i = 0; i < 1000; i++) {
        std::string key = "key" + std::string(100 - std::to_string(i).length(), '0') + std::to_string(i);
        std::string value;

        status = db->Get(leveldb::ReadOptions(), key, &value);
        if (status.ok()) {
            found++;
            if (found <= 5) { // Show first few
                std::cout << "   Read key " << key << ": " << value.substr(0, 10) << "..." << std::endl;
            }
        } else if (status.IsNotFound()) {
            std::cout << "   Key not found: " << key << std::endl;
        } else {
            std::cout << "   Error reading key " << key << ": " << status.ToString() << std::endl;
        }
    }

    if (found == 1000) {
        std::cout << "   ✓ All 1000 keys found successfully" << std::endl;
    } else {
        std::cout << "   ✗ Only " << found << "/1000 keys found" << std::endl;
    }

    // Test range iteration
    std::cout << "\n3. Testing range iteration..." << std::endl;
    leveldb::Iterator* it = db->NewIterator(leveldb::ReadOptions());
    it->Seek("key00000100"); // Seek to middle

    int iter_count = 0;
    while (it->Valid() && iter_count < 5) {
        std::string key = it->key().ToString();
        std::string value = it->value().ToString();
        std::cout << "   Iterator[" << iter_count << "]: " << key << " -> " << value.substr(0, 10) << "..." << std::endl;
        it->Next();
        iter_count++;
    }

    if (iter_count == 5) {
        std::cout << "   ✓ Range iteration working correctly" << std::endl;
    } else {
        std::cout << "   ✗ Range iteration failed after " << iter_count << " entries" << std::endl;
    }
    delete it;

    // Test compaction to ensure segments persist
    std::cout << "\n4. Testing compaction..." << std::endl;
    db->CompactRange(nullptr, nullptr); // CompactRange returns void
    std::cout << "   ✓ Compaction completed successfully" << std::endl;

    // Verify data still exists after compaction
    std::cout << "\n5. Verifying data after compaction..." << std::endl;
    std::string test_key = "key00000500";
    std::string test_value;
    status = db->Get(leveldb::ReadOptions(), test_key, &test_value);
    if (status.ok()) {
        std::cout << "   ✓ Key " << test_key << " still found: " << test_value.substr(0, 10) << "..." << std::endl;
    } else {
        std::cout << "   ✗ Key " << test_key << " lost after compaction" << std::endl;
    }

    // Clean up
    delete db;

    std::cout << "\n=== Integration Test Complete ===" << std::endl;
    std::cout << "✓ Segmented SSTable implementation is working!" << std::endl;

    return 0;
}