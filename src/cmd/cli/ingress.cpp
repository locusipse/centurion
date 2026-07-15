#include "ingress.hpp"

#include <utility>

namespace centurion::cli {

auto exit_code_for(ingress_error_code code) noexcept -> int {
  switch (code) {
  case ingress_error_code::invalid_argument:
    return 2;
  case ingress_error_code::not_found:
    return 3;
  case ingress_error_code::conflict:
    return 4;
  case ingress_error_code::failed_precondition:
  case ingress_error_code::resource_exhausted:
    return 5;
  case ingress_error_code::unavailable:
  case ingress_error_code::cancelled:
  case ingress_error_code::internal:
    return 1;
  }
  std::unreachable();
}

} // namespace centurion::cli
