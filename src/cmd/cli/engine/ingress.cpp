/**
 * @file
 * @brief Implements common CLI ingress error-to-exit-code mapping.
 *
 * All transport adapters report through the private ingress vocabulary declared in `ingress.hpp`, allowing command
 * dispatch to preserve one stable process-exit contract.
 * @see ingress.hpp
 */
#include "ingress.hpp"

#include <utility>

namespace centurion::cli {

auto exit_code_for(ingress_error_code code) noexcept -> int {
  switch (code) {
  case ingress_error_code::unauthenticated:
  case ingress_error_code::permission_denied:
    return 1;
  case ingress_error_code::invalid_argument:
    return 2;
  case ingress_error_code::not_found:
    return 3;
  case ingress_error_code::already_exists:
  case ingress_error_code::conflict:
  case ingress_error_code::aborted:
    return 4;
  case ingress_error_code::failed_precondition:
  case ingress_error_code::resource_exhausted:
    return 5;
  case ingress_error_code::unavailable:
  case ingress_error_code::deadline_exceeded:
  case ingress_error_code::cancelled:
  case ingress_error_code::internal:
    return 1;
  }
  std::unreachable();
}

} // namespace centurion::cli
