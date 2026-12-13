#ifndef WFPG_POSTGRES_FORMAT_H
#define WFPG_POSTGRES_FORMAT_H

#include <string>

namespace wfpg {
namespace protocol {

class PostgresCellView;
bool format_temporal(const PostgresCellView& cell, std::string& out);

} // namespace protocol
} // namespace wfpg

#endif
