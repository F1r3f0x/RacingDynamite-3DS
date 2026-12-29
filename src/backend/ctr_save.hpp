#ifndef RD_CTR_SAVE_HPP
#define RD_CTR_SAVE_HPP

#include <cstdint>
#include <span>
#include <string>

namespace rd::ctr {

// Reserve sibling .tmp and .bak files. Each save has a single writer.
bool write_save(const std::string& path, std::span<const std::uint8_t> bytes);

// For streaming writers that have checked both writes and fclose(path + ".tmp").
bool promote_save(const std::string& path);

// Return the primary path, a readable backup if restoration failed, or an empty string.
std::string recover_save(const std::string& path);
bool erase_save(const std::string& path);

} // namespace rd::ctr

#endif // RD_CTR_SAVE_HPP
