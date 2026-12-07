#include "dram_perf_model_detailed.h"
#include "simulator.h"
#include "config.h"
#include "config.hpp"
#include "stats.h"
#include "shmem_perf.h"
#include "subsecond_time.h"
#include "utils.h"

//#define DEBUG_PRINT


DramPerfModelDetailed::DramPerfModelDetailed(core_id_t core_id, UInt32 cache_block_size, AddressHomeLookup* address_home_lookup)
   : DramPerfModel(core_id, cache_block_size)
   , m_core_id(core_id)
   , m_address_home_lookup(address_home_lookup)
   , m_num_banks           (Sim()->getCfg()->getInt("perf_model/dram/ddr/num_banks"))
   , m_num_banks_log2      (floorLog2(m_num_banks))
   , m_num_bank_groups     (Sim()->getCfg()->getInt("perf_model/dram/ddr/num_bank_groups"))
   , m_num_ranks           (Sim()->getCfg()->getInt("perf_model/dram/ddr/num_ranks"))
   , m_rank_offset         (Sim()->getCfg()->getInt("perf_model/dram/ddr/rank_offset"))
   , m_num_channels        (Sim()->getCfg()->getInt("perf_model/dram/ddr/num_channels"))
   , m_channel_offset      (Sim()->getCfg()->getInt("perf_model/dram/ddr/channel_offset"))
   , m_home_lookup_bit     (Sim()->getCfg()->getInt("perf_model/dram_directory/home_lookup_param"))
   , m_total_ranks         (m_num_ranks * m_num_channels)
   , m_banks_per_channel   (m_num_banks * m_num_ranks)
   , m_banks_per_bank_group (m_num_banks / m_num_bank_groups)
   , m_total_banks         (m_banks_per_channel * m_num_channels)
   , m_total_bank_groups   (m_num_bank_groups * m_num_ranks * m_num_channels)
   , m_data_bus_width      (Sim()->getCfg()->getInt("perf_model/dram/ddr/data_bus_width"))   // In bits
   , m_dram_speed          (Sim()->getCfg()->getInt("perf_model/dram/ddr/dram_speed"))       // In MHz
   , m_dram_page_size      (Sim()->getCfg()->getInt("perf_model/dram/ddr/dram_page_size"))
   , m_dram_page_size_log2 (floorLog2(m_dram_page_size))
   , m_open_page_mapping   (Sim()->getCfg()->getBool("perf_model/dram/ddr/open_page_mapping"))
   , m_column_offset       (Sim()->getCfg()->getInt("perf_model/dram/ddr/column_offset"))
   , m_column_hi_offset    (m_dram_page_size_log2 - m_column_offset + m_num_banks_log2) // Offset for higher order column bits
   , m_bank_offset         (m_dram_page_size_log2 - m_column_offset) // Offset for bank bits
   , m_randomize_address   (Sim()->getCfg()->getBool("perf_model/dram/ddr/randomize_address"))
   , m_randomize_offset    (Sim()->getCfg()->getInt("perf_model/dram/ddr/randomize_offset"))
   , m_column_bits_shift   (Sim()->getCfg()->getInt("perf_model/dram/ddr/column_bits_shift"))
   , m_bus_bandwidth       (m_dram_speed * m_data_bus_width / 1000.0) // In bits/ns: MT/s=transfers/us * bits/transfer
   , m_bank_keep_open      (SubsecondTime::NS() * static_cast<uint64_t> (Sim()->getCfg()->getFloat("perf_model/dram/ddr/bank_keep_open")))
   , m_bank_open_delay     (SubsecondTime::NS() * static_cast<uint64_t> (Sim()->getCfg()->getFloat("perf_model/dram/ddr/bank_open_delay")))
   , m_bank_close_delay    (SubsecondTime::NS() * static_cast<uint64_t> (Sim()->getCfg()->getFloat("perf_model/dram/ddr/bank_close_delay")))
   , m_dram_access_cost    (SubsecondTime::NS() * static_cast<uint64_t> (Sim()->getCfg()->getFloat("perf_model/dram/ddr/access_cost")))
   , m_intercommand_delay  (SubsecondTime::NS() * static_cast<uint64_t> (Sim()->getCfg()->getFloat("perf_model/dram/ddr/intercommand_delay")))
   , m_intercommand_delay_short  (SubsecondTime::NS() * static_cast<uint64_t> (Sim()->getCfg()->getFloat("perf_model/dram/ddr/intercommand_delay_short")))
   , m_intercommand_delay_long  (SubsecondTime::NS() * static_cast<uint64_t> (Sim()->getCfg()->getFloat("perf_model/dram/ddr/intercommand_delay_long")))
   , m_controller_delay    (SubsecondTime::NS() * static_cast<uint64_t> (Sim()->getCfg()->getFloat("perf_model/dram/ddr/controller_delay")))
   , m_refresh_interval    (SubsecondTime::NS() * static_cast<uint64_t> (Sim()->getCfg()->getFloat("perf_model/dram/ddr/refresh_interval")))
   , m_refresh_length      (SubsecondTime::NS() * static_cast<uint64_t> (Sim()->getCfg()->getFloat("perf_model/dram/ddr/refresh_length")))
   , m_localdram_size       (Sim()->getCfg()->getInt("perf_model/dram/localdram_size"))// Move data if greater than
   , m_banks               (m_total_banks)
   , m_page_hits           (0)
   , m_page_empty          (0)
   , m_page_closing        (0)
   , m_page_miss           (0)
   , m_page_conflict_metadata_to_data(0)
   , m_page_conflict_data_to_metadata(0)
   , m_page_conflict_data_to_data(0)
   , m_page_conflict_metadata_to_metadata(0)
   , m_received_request_from_the_past(0)
   , m_received_request_from_the_unknown_past(0)
   , m_received_request_from_the_present(0)
   , m_total_queueing_delay(SubsecondTime::Zero())
   , m_total_access_latency(SubsecondTime::Zero())
   , m_total_bank_queueing_delay(SubsecondTime::Zero())
   , m_total_command_queueing_delay(SubsecondTime::Zero())
   , m_total_refresh_delay(SubsecondTime::Zero())
   , constant_time_policy(Sim()->getCfg()->getBool("perf_model/dram/ddr/constant_time_policy"))
   , selective_constant_time_policy(Sim()->getCfg()->getBool("perf_model/dram/ddr/selective_constant_time_policy"))
   , open_row_policy(Sim()->getCfg()->getBool("perf_model/dram/ddr/open_row_policy"))
 {


    
     String name("dram"); 
   if (Sim()->getCfg()->getBool("perf_model/dram/queue_model/enabled"))
   {

      for(UInt32 channel = 0; channel < m_num_channels; ++channel) {
         
         m_queue_model.push_back(QueueModel::create(
            name + "-queue-" + itostr(channel), core_id, Sim()->getCfg()->getString("perf_model/dram/queue_model/type"),
            m_bus_bandwidth.getRoundedLatency(8))); // bytes to bits

      } 
      
   }

   
   registerStatsMetric("dram", core_id, "total-access-latency", &m_total_access_latency);
   registerStatsMetric("dram", core_id, "total-queueing-delay", &m_total_queueing_delay);
   registerStatsMetric("dram", core_id, "latency-requests", &m_num_accesses);
   registerStatsMetric("dram", core_id, "total-bank-queueing-delay", &m_total_bank_queueing_delay);
   registerStatsMetric("dram", core_id, "total-command-queueing-delay", &m_total_command_queueing_delay);
   registerStatsMetric("dram", core_id, "total-refresh-delay", &m_total_refresh_delay);
   m_rank_ready.assign(m_total_ranks, SubsecondTime::Zero());
   m_bank_group_ready.assign(m_total_bank_groups, SubsecondTime::Zero());

   for (UInt32 bank = 0; bank < m_total_banks; ++bank)
   {
      m_banks[bank].core_id = -1;
      m_banks[bank].open_page = -1;
      m_banks[bank].t_avail = SubsecondTime::Zero();
      m_banks[bank].open_page_type = NOT_METADATA;
   }
   
   LOG_ASSERT_ERROR(cache_block_size == 64, "Hardcoded for 64-byte cache lines");
   LOG_ASSERT_ERROR(m_column_offset <= m_dram_page_size_log2, "Column offset exceeds bounds!");
   if(m_randomize_address)
      LOG_ASSERT_ERROR(m_num_bank_groups == 4 || m_num_bank_groups == 8, "Number of bank groups incorrect for address randomization!");
   
   registerStatsMetric("ddr", core_id, "page-hits", &m_page_hits);
   registerStatsMetric("ddr", core_id, "page-empty", &m_page_empty);
   registerStatsMetric("ddr", core_id, "page-closing", &m_page_closing);
   registerStatsMetric("ddr", core_id, "page-miss", &m_page_miss);
   registerStatsMetric("ddr", core_id, "page-conflict-data-to-metadata", &m_page_conflict_data_to_metadata);
   registerStatsMetric("ddr", core_id, "page-conflict-metadata-to-data", &m_page_conflict_metadata_to_data);
   registerStatsMetric("ddr", core_id, "page-conflict-metadata-to-metadata", &m_page_conflict_metadata_to_metadata);
   registerStatsMetric("ddr", core_id, "page-conflict-data-to-data", &m_page_conflict_data_to_data);


   registerStatsMetric("dram", core_id, "received-request-from-the-past", &m_received_request_from_the_past);
   registerStatsMetric("dram", core_id, "received-request-from-the-unknown-past", &m_received_request_from_the_unknown_past);
   registerStatsMetric("dram", core_id, "received-request-from-present", &m_received_request_from_the_present);

   
}

DramPerfModelDetailed::~DramPerfModelDetailed()
{

   if (m_queue_model.size())
   {
      for(UInt32 channel = 0; channel < m_num_channels; ++channel)
         delete m_queue_model[channel];
   }

}

UInt64
DramPerfModelDetailed::parseAddressBits(UInt64 address, UInt32 &data, UInt32 offset, UInt32 size, UInt64 base_address = 0)
{
   //parse data from the address based on the offset and size, return the address without the bits used to parse the data.
   UInt32 log2_size = floorLog2(size);
   if (base_address != 0) {
      data = (base_address >> offset) % size;
   } else {
      data = (address >> offset) % size;
   }
   return ((address >> (offset + log2_size)) << offset) | (address & ((1 << offset) - 1));
}

void
DramPerfModelDetailed::parseDeviceAddress(IntPtr address, UInt32 &channel, UInt32 &rank, UInt32 &bank_group, UInt32 &bank, UInt32 &column, UInt64 &page)
{
   // Construct DDR address which has bits used for interleaving removed
   UInt64 linearAddress = m_address_home_lookup->getLinearAddress(address);
   UInt64 address_bits = linearAddress >> 6;


   #ifdef DEBUG_PRINT
      std::cout << "Address bits: " << std::bitset<64>(address_bits) << std::endl;
   #endif

   if (m_open_page_mapping)
   {
      // Open-page mapping: column address is bottom bits, then bank, then page
      if(m_column_offset)
      {
         // Column address is split into 2 halves ColHi and ColLo and
         // the address looks like: | Page | ColHi | Bank | ColLo |
         // m_column_offset specifies the number of ColHi bits
         column = (((address_bits >> m_column_hi_offset) << m_bank_offset)
               | (address_bits & ((1 << m_bank_offset) - 1))) % m_dram_page_size;
         address_bits = address_bits >> m_bank_offset;
         bank_group = address_bits % m_num_bank_groups;
         bank = address_bits % m_num_banks;
         address_bits = address_bits >> (m_num_banks_log2 + m_column_offset);
      }
      else
      {
         channel = address_bits % m_num_channels; address_bits /= m_num_channels;
         
         #ifdef DEBUG_PRINT
            std::cout << "Channel: " << channel << std::endl;
         #endif
         column = address_bits % m_dram_page_size; address_bits /= m_dram_page_size;

         #ifdef DEBUG_PRINT
            std::cout << "Column: " << column << std::endl;
         #endif




         rank = address_bits % m_num_ranks; address_bits /= m_num_ranks;
         
         #ifdef DEBUG_PRINT
            std::cout << "Rank: " << rank << std::endl;
         #endif

         bank_group = address_bits % m_num_bank_groups;

         #ifdef DEBUG_PRINT
            std::cout << "Bank Group: " << bank_group << std::endl;
         #endif

         bank = address_bits % m_num_banks; address_bits /= m_num_banks;

         #ifdef DEBUG_PRINT
            std::cout << "Bank: " << bank << std::endl;
         #endif
      }
      page = address_bits;

      #ifdef DEBUG_PRINT
         std::cout << "Page: " << page << std::endl;
      #endif

#if 0
      // Test address parsing done in this function for open page mapping
      std::bitset<10> bs_col (column);
      std::string str_col = bs_col.to_string<char,std::string::traits_type,std::string::allocator_type>();
      std::stringstream ss_original, ss_recomputed;
      ss_original << std::bitset<64>(linearAddress >> m_block_size_log2) << std::endl;
      ss_recomputed << std::bitset<50>(page) << str_col.substr(0,m_column_offset) << std::bitset<4>(bank)
         << str_col.substr(m_column_offset, str_col.length()-m_column_offset) << std::endl;
      LOG_ASSERT_ERROR(ss_original.str() == ss_recomputed.str(), "Error in device address parsing!");
#endif
   }
   else
   {
      bank_group = address_bits % m_num_bank_groups;
      bank = address_bits % m_num_banks;
      address_bits /= m_num_banks;

      // Closed-page mapping: column address is bits X+banksize:X, row address is everything else
      // (from whatever is left after cutting channel/rank/bank from the bottom)
      column = (address_bits >> m_column_bits_shift) % m_dram_page_size;
      page = (((address_bits >> m_column_bits_shift) / m_dram_page_size) << m_column_bits_shift)
           | (address_bits & ((1 << m_column_bits_shift) - 1));
   }

   if(m_randomize_address)
   {
      std::bitset<3> row_bits(page >> m_randomize_offset);                 // Row[offset+2:offset]
      UInt32 row_bits3 = row_bits.to_ulong();
      row_bits[2] = 0;
      UInt32 row_bits2 = row_bits.to_ulong();
      bank_group ^= ((m_num_bank_groups == 8) ? row_bits3 : row_bits2);    // BankGroup XOR Row
      bank /= m_num_bank_groups;
      bank ^= row_bits2;                                                   // Bank XOR Row
      bank = m_banks_per_bank_group * bank_group + bank;
      rank = (m_num_ranks > 1) ? rank ^ row_bits[0] : rank;                // Rank XOR Row
   }

   //printf("[%2d] address %12lx linearAddress %12lx channel %2x rank %2x bank_group %2x bank %2x page %8lx crb %4u\n", m_core_id, address, linearAddress, channel, rank, bank_group, bank, page, (((channel * m_num_ranks) + rank) * m_num_banks) + bank);
}


SubsecondTime
DramPerfModelDetailed::getAccessLatency(SubsecondTime pkt_time, UInt64 pkt_size, core_id_t requester, IntPtr address, DramCntlrInterface::access_t access_type, ShmemPerf *perf,bool is_metadata)
{
   // UInt64 phys_page =  address & ~((UInt64(1) << 12) - 1); //Assuming 4K page 
   // UInt64 cacheline =  address & ~((UInt64(1) << 6) - 1); //Assuming 4K page 

   UInt32 channel, rank, bank_group, bank, column;
   UInt64 page;
   parseDeviceAddress(address, channel, rank, bank_group, bank, column, page);
   const UInt64 crb = (channel * m_num_ranks * m_num_banks) + rank * m_num_banks + bank;
   const UInt64 cr = channel * m_num_ranks + rank;
   const UInt64 crbg = (channel * m_num_ranks * m_num_bank_groups) + rank * m_num_bank_groups + bank_group;
   LOG_ASSERT_ERROR(crb < m_total_banks && cr < m_total_ranks && crbg < m_total_bank_groups,
                    "DDR device address out of bounds");
   BankInfo &state = m_banks[crb];
   perf->updateTime(pkt_time);
   SubsecondTime now = pkt_time + m_controller_delay;
   perf->updateTime(now, ShmemPerf::DRAM_CNTLR);

   // Conservative FCFS reservations in simulator call order. A late timestamp
   // waits behind reserved work instead of rewriting an earlier bank state or
   // inserting overlapping intervals. This is not an FR-FCFS memory controller.
   if (now < state.t_avail) {
      ++m_received_request_from_the_past;
      m_total_bank_queueing_delay += state.t_avail - now;
      now = state.t_avail;
   } else ++m_received_request_from_the_present;
   perf->updateTime(now, ShmemPerf::DRAM_BANK_PENDING);

   enum RowOutcome { Hit, Conflict, Closing, Empty } outcome = Empty;
   const bool refresh = m_refresh_interval != SubsecondTime::Zero() && m_refresh_length != SubsecondTime::Zero();
   LOG_ASSERT_ERROR(!refresh || (m_refresh_length < m_refresh_interval &&
      m_bank_close_delay * 2 + m_bank_open_delay + m_dram_access_cost < m_refresh_interval - m_refresh_length),
      "DDR refresh interval cannot accommodate a bank transaction");
   const SubsecondTime before_refresh = now;
   SubsecondTime row_ready, command, data_ready, bank_ready;
   for (;;) {
      if (refresh) {
         const SubsecondTime base = (now.getFS() / m_refresh_interval.getFS()) * m_refresh_interval;
         if (now < base + m_refresh_length) now = base + m_refresh_length;
      }
      bool valid_row = state.open_page != IntPtr(-1);
      if (refresh && state.t_avail.getFS() / m_refresh_interval.getFS() != now.getFS() / m_refresh_interval.getFS())
         valid_row = false; // A completed refresh closes the row.
      SubsecondTime setup = SubsecondTime::Zero();
      if (valid_row && now <= state.t_avail + m_bank_keep_open) {
         if (state.open_page == page) outcome = Hit;
         else { outcome = Conflict; setup = m_bank_close_delay + m_bank_open_delay; }
      } else if (valid_row && now < state.t_avail + m_bank_keep_open + m_bank_close_delay) {
         outcome = Closing;
         setup = state.t_avail + m_bank_keep_open + m_bank_close_delay - now + m_bank_open_delay;
      } else { outcome = Empty; setup = m_bank_open_delay; }
      row_ready = now + setup;
      // Reserve rank and bank-group command spacing at ONE common issue time.
      // Taking two independent queue delays can reserve different times.
      command = std::max(row_ready, std::max(m_rank_ready[cr], m_bank_group_ready[crbg]));
      data_ready = command + m_dram_access_cost;
      bank_ready = data_ready + (open_row_policy ? SubsecondTime::Zero() : m_bank_close_delay);
      if (refresh) {
         const SubsecondTime next_refresh = (now.getFS() / m_refresh_interval.getFS() + 1) * m_refresh_interval;
         if (bank_ready > next_refresh) {
            now = next_refresh + m_refresh_length;
            continue; // Replan without changing row state or reserving resources.
         }
      }
      break;
   }
   m_total_refresh_delay += now - before_refresh;
   perf->updateTime(now, ShmemPerf::DRAM_REFRESH);
   perf->updateTime(row_ready, ShmemPerf::DRAM_BANK_CONFLICT);
   m_total_command_queueing_delay += command - row_ready;
   perf->updateTime(command, ShmemPerf::DRAM_DEVICE);
   m_rank_ready[cr] = command + (m_num_bank_groups > 1 ? m_intercommand_delay_short : m_intercommand_delay);
   m_bank_group_ready[crbg] = command + m_intercommand_delay_long;
   switch (outcome) {
      case Hit: ++m_page_hits; break;
      case Empty: ++m_page_empty; break;
      case Closing: ++m_page_closing; break;
      case Conflict:
         ++m_page_miss;
         if (state.open_page_type == METADATA && is_metadata) ++m_page_conflict_metadata_to_metadata;
         else if (state.open_page_type == METADATA) ++m_page_conflict_metadata_to_data;
         else if (is_metadata) ++m_page_conflict_data_to_metadata;
         else ++m_page_conflict_data_to_data;
         break;
   }
   state.core_id = requester;
   state.open_page = open_row_policy ? page : IntPtr(-1);
   state.open_page_type = is_metadata ? METADATA : NOT_METADATA;
   state.t_avail = bank_ready;
   now = data_ready;
   perf->updateTime(now, ShmemPerf::DRAM_DEVICE);
   const SubsecondTime transfer = m_bus_bandwidth.getRoundedLatency(8 * pkt_size);
   const SubsecondTime queue = m_queue_model.empty() ? SubsecondTime::Zero() : m_queue_model[channel]->computeQueueDelay(now, transfer, requester);
   now += queue;
   perf->updateTime(now, ShmemPerf::DRAM_QUEUE);
   now += transfer;
   perf->updateTime(now, ShmemPerf::DRAM_BUS);
   ++m_num_accesses;
   m_total_access_latency += now - pkt_time;
   m_total_queueing_delay += queue;
   return now - pkt_time;
}
