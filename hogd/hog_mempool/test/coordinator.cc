#include <charconv>
#include <chrono>
#include <cstdlib>
#include <format>
#include <future>
#include <print>
#include <string>
#include <system_error>

#include "hogd/base/log.h"
#include "hogd/base/network.h"
#include "hogd/base/network_hash.h"
#include "hogd/base/rpc_message_size.h"
#include "hogd/base/rpc_server.h"
#include "hogd/base/types.h"
#include "hogd/hog_mempool/shared.h"
#include "hogd/hog_mempool/test/coordinator.h"
#include "hogd/hog_mempool/test/loadgen.h"
#include "hogd/init.h"
#include "hogd/version.h"
#include "sched_coord.hh"
#include "types.hh"
#include "x23/sockio.h"

namespace hogd {

namespace {

constexpr uint16_t kSchedulerServerPort = 7888;

std::string
create_address(uint16_t port)
{
  std::string hostname;
  CHECK_EQ(get_hostname(hostname), 0);
  return std::format("{}:{}", hostname, port);
}

int
coordinator_init(const std::string &mempool_address,
                 const std::string &loadgen_address, size_t lookahead,
                 const NetworkHash &network_hash,
                 const std::string &advertise_host)
{
  // Start the coordinator server.
  RpcServer<CoordinatorSchedRpc> sched;
  sched->max_message_size_ = kBulkRpcMaxMessageSize;
  CHECK_EQ(sched.start_server(kSchedulerServerPort), kSchedulerServerPort);

  // Register with the mempool.
  x23::HostPort host_port;
  if (!host_port.parse(mempool_address)) {
    panic("Invalid mempool address: {}", mempool_address);
  }

  sched_coord_client_t client =
      create_client<SchedulerCoord1>(
          host_port, /*retry=*/true,
          /*max_message_size=*/kBulkRpcMaxMessageSize)()
          .value();
  const std::string address_for_sched =
      advertise_host.empty()
          ? create_address(kSchedulerServerPort)
          : std::format("{}:{}", advertise_host, kSchedulerServerPort);
  CoordCard card{.protocol = version::kHogdProtocol(),
                 .address_for_sched = address_for_sched.c_str()};
  CHECK_EQ(client.schedulercoord_intro_coord(card)(),
           CoordinatorRegistrationOutcome::CoordinatorRegistrationOK);

  // We are using loadgen to feed the mempool with traffic. Thus, we need to
  // connect to the loadgen server.
  LoadgenClientManager loadgen(loadgen_address, client, *sched->impl(),
                               /*num_accounts=*/10'000, network_hash);

  info("coordinator initialization complete.");

  // On the cluster, leave time inside the 180s mempool lifetime to drain
  // the last pending commits before the harness stops the servers.
  using Clock = std::chrono::steady_clock;
  const auto deadline = advertise_host.empty()
                            ? Clock::time_point::max()
                            : Clock::now() + std::chrono::seconds(135);
  loadgen.run(/*print_stats=*/true, lookahead, deadline);
  // Wait forever.
  std::promise<void>().get_future().wait();

  // TODO(jhumphri): Implement shutdown path.

  return 0;
}

} // namespace

} // namespace hogd

int
main(int argc, char *argv[]) // NOLINT(bugprone-exception-escape)
{
  int ret = hogd::hogd_init(argc, argv);
  if (ret)
    return ret;
  hogd::info("starting coordinator server!");

  size_t lookahead = 0;
  if (argc != 3 && argc != 4 && argc != 6) {
    std::println("usage: coordinator mempool_address loadgen_address "
                 "[lookahead [network_hash advertise_host]]");
    return EXIT_FAILURE;
  }
  if (argc >= 4) {
    const std::string arg(argv[3]);
    const auto *end = arg.data() + arg.size();
    auto [ptr, ec] = std::from_chars(arg.c_str(), end, lookahead);
    if (ec != std::errc{} || ptr != end) {
      std::println("lookahead must be a nonnegative integer");
      return EXIT_FAILURE;
    }
  }
  hogd::NetworkHash network_hash{};
  std::string advertise_host;
  if (argc == 6) {
    const auto parsed = hogd::parse_network_hash(argv[4]);
    if (!parsed) {
      std::println("invalid network hash");
      return EXIT_FAILURE;
    }
    network_hash = *parsed;
    advertise_host = argv[5];
  }

  std::string mempool_address = argv[1];
  std::string loadgen_address = argv[2];
  return hogd::coordinator_init(mempool_address, loadgen_address, lookahead,
                                network_hash, advertise_host);
}
