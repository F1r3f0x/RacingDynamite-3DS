#ifndef RD_CTR_VFS_HPP
#define RD_CTR_VFS_HPP

#include <rd/core/hal/vfs.hpp>

#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace rd::ctr {

class CtrVfs final : public rd::hal::IFileSystem {
  public:
    explicit CtrVfs(std::string data_root = "sdmc:/3ds/RacingDynamite/data",
                    std::string user_root = "sdmc:/3ds/RacingDynamite/profile");

    bool exists(std::string_view rel_path) const override;
    bool read_file(std::string_view rel_path, std::vector<rd::u8>& out) const override;
    bool file_size(std::string_view rel_path, std::size_t& size) const override;
    bool write_user_file(std::string_view rel_path, std::span<const rd::u8> data) override;
    std::vector<std::string> list_dir(std::string_view rel_dir) const override;
    std::vector<rd::hal::DirEntry> list_dir_entries(std::string_view rel_dir) const override;

    bool has_required_data() const;
    const std::string& data_root() const noexcept { return data_root_; }
    const std::string& user_root() const noexcept { return user_root_; }

  private:
    std::string resolve_path(const std::string& root, std::string_view rel_path) const;
    const std::vector<rd::hal::DirEntry>& cached_dir(const std::string& dir_path) const;
    void invalidate_dir(const std::string& dir_path);

    std::string data_root_;
    std::string user_root_;
    mutable std::unordered_map<std::string, std::vector<rd::hal::DirEntry>> dir_cache_;
};

} // namespace rd::ctr

#endif // RD_CTR_VFS_HPP
