// SPDX-License-Identifier: MIT
// Host ASan+UBSan+TSan unit test for patches/xnu-x1e/0056-x1e-sched-amp-allp-topology.patch.
//
// Validates XNU sched_amp homogeneous all-P (12P / 3x4P) fallback, 3-cluster
// symmetric load balancing, Aff2 L2 cache sharing, concurrency safety, and
// strict zero-regression on default 8P+4E:
//   1. Boot-time sched_init() initialization WITHOUT ml_cpu_init_completed()
//      (X1E !USE_APPLEARMSMP path: immediate 3-cluster balancing on boot).
//   2. Boot assertions in sched_amp_cpu_init_completed() (12P, 8P+4E, all-E, cpus=N).
//   3. sched_amp_qos_max_parallelism() across all 7 QoS classes x 3 perfctl policies
//      (DEFAULT, RESTRICT_E, FOLLOW_GROUP) x options (LOGICAL, SHARED_RSRC, REALTIME).
//   4. recommended_pset_type(), sched_amp_choose_node(), sched_amp_thread_eligible_for_pset(),
//      thread_soft_bind_pset_type('E'/'P'), thread_soft_bind_pset_id(..., ELIGIBLE_ONLY).
//   5. Full S2Idle/PSCI deep sleep 12->1->0 (PENDING_OFFLINE)->1..12 lifecycle,
//      thread_setrun() master_processor fallback, and sched_rt_choose_processor() +
//      sched_iterate_psets_ordered() with sched_num_psets == 1.
//   6. ml_cpu_cache_sharing(2, ...) / hw.perflevel0.cpusperl2 / hw.cacheconfig[2]
//      reporting 4 on 12P (and 2 on cpus=2) while preserving 8P+4E (8 / 4) unchanged.
//   7. 3-cluster (4+4+4 & 10-core 4+3+3) symmetric load balancing and strict
//      post-dispatch skew <= 1 hint-shedding ({1,0,0}, {2,1,1}, {3,2,2} shed;
//      {0,0,0}, {1,1,1}, {2,2,2}, {3,3,3} stay 100% cache-sticky).
//   8. 20,000-step 8P+4E differential fuzz test (stock vs 0056: 100% identical).
//   9. 8-thread pthread TSan concurrency stress test + concurrent re-init calls to
//      sched_amp_allp_init_phys_clusters() verifying zero data race.
//  10. 10,000-step randomized mixed-QoS workload simulation on 12P.
//  11. Static contract audit of 0056-x1e-sched-amp-allp-topology.patch (6 files, 0 sysctls).
//
// Build & run:
//   clang -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -fsanitize=address,undefined \
//     tools/stage1-kernel/test_sched_amp_allp.c -o /tmp/test_sched_amp_allp_asan \
//     && /tmp/test_sched_amp_allp_asan
//   clang -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -fsanitize=thread \
//     tools/stage1-kernel/test_sched_amp_allp.c -o /tmp/test_sched_amp_allp_tsan \
//     && /tmp/test_sched_amp_allp_tsan

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_CPUS 16
#define MAX_CPU_CLUSTERS 2
#define MAX_PSETS 2
#define SCHED_AMP_ALLP_MAX_PHYS_CLUSTERS 4u

typedef uint8_t pset_id_t;
#define PSET_ID_INVALID ((pset_id_t)0xFFu)
#define THREAD_BOUND_PSET_NONE ((pset_id_t)0xFFu)
#define THREAD_BIND_ELIGIBLE_ONLY 0x1u
#define THREAD_UNBIND 0x2u

#define BIT(b) (1ULL << (b))

typedef enum {
	PSET_AMP_E = 0,
	PSET_AMP_P = 1,
	MAX_PSET_TYPES = 2,
} pset_type_t;

typedef enum {
	CLUSTER_TYPE_SMP = 0,
	CLUSTER_TYPE_E = 1,
	CLUSTER_TYPE_P = 2,
	MAX_CPU_TYPES = 3,
} cluster_type_t;

typedef enum {
	PROCESSOR_OFF_LINE = 0,
	PROCESSOR_START = 1,
	PROCESSOR_IDLE = 2,
	PROCESSOR_DISPATCHING = 3,
	PROCESSOR_RUNNING = 4,
	PROCESSOR_PENDING_OFFLINE = 5,
	PROCESSOR_STATE_LEN = 6,
} processor_state_t;

typedef enum {
	SCHED_PERFCTL_POLICY_DEFAULT = 0,
	SCHED_PERFCTL_POLICY_RESTRICT_E = 1,
	SCHED_PERFCTL_POLICY_FOLLOW_GROUP = 2,
} sched_perfctl_class_policy_t;

enum {
	THREAD_QOS_UNSPECIFIED = 0,
	THREAD_QOS_MAINTENANCE = 1,
	THREAD_QOS_BACKGROUND = 2,
	THREAD_QOS_UTILITY = 3,
	THREAD_QOS_DEFAULT = 4,
	THREAD_QOS_USER_INITIATED = 5,
	THREAD_QOS_USER_INTERACTIVE = 6,
};

#define QOS_PARALLELISM_COUNT_LOGICAL           0x1ULL
#define QOS_PARALLELISM_REALTIME                0x2ULL
#define QOS_PARALLELISM_CLUSTER_SHARED_RESOURCE 0x4ULL

#define MAXPRI_THROTTLE    4
#define BASEPRI_UTILITY    20
#define BASEPRI_DEFAULT    31
#define BASEPRI_FOREGROUND 47
#define BASEPRI_RTQUEUES   96

#define KERN_SUCCESS          0
#define KERN_INVALID_ARGUMENT 4
#define KERN_FAILURE          5
#define KERN_INVALID_VALUE    32
#define KERN_INVALID_POLICY   46

typedef struct {
	unsigned int cpu_id;
	uint32_t phys_id;
	unsigned int cluster_id;
	cluster_type_t cluster_type;
} ml_topology_cpu_t;

typedef struct {
	unsigned int cluster_id;
	cluster_type_t cluster_type;
	unsigned int num_cpus;
	unsigned int first_cpu_id;
	uint64_t cpu_mask;
} ml_topology_cluster_t;

typedef struct {
	unsigned int num_cpus;
	unsigned int num_clusters;
	unsigned int cluster_types;
	unsigned int cluster_type_num_cpus[MAX_CPU_TYPES];
	unsigned int cluster_type_num_clusters[MAX_CPU_TYPES];
	ml_topology_cpu_t *cpus;
	ml_topology_cluster_t *clusters;
} ml_topology_info_t;

struct run_queue {
	int count;
	int highq;
	int urgency;
};

struct processor_set;
struct pset_node {
	pset_type_t pset_type;
	struct processor_set *psets;
	uint64_t pset_map;
};

struct processor_set {
	pset_type_t pset_type;
	pset_id_t pset_id;
	struct pset_node *node;
	struct processor_set *pset_list;
	uint64_t cpu_bitmask;
	uint64_t recommended_bitmask;
	uint64_t cpu_state_map[PROCESSOR_STATE_LEN];
	uint64_t pending_spill_cpu_mask;
	uint64_t perfcontrol_cpu_preferred_bitmask;
	uint64_t perfcontrol_cpu_migration_bitmask;
	int cpu_preferred_last_chosen;
	uint32_t cpu_set_count;
	uint32_t online_processor_count;
	struct run_queue pset_runq;
	int load_average;
	pthread_mutex_t mtx;
	bool locked;
};

typedef struct processor_set *processor_set_t;
typedef struct pset_node *pset_node_t;

struct processor {
	int cpu_id;
	processor_set_t processor_set;
	processor_state_t state;
	bool is_recommended;
	int current_pri;
	pset_type_t current_recommended_pset_type;
	struct run_queue runq;
	struct processor *processor_list;
};
typedef struct processor *processor_t;

struct thread_group {
	cluster_type_t recommendation;
};

struct task {
	bool is_kernel;
	bool use_pset_hint;
	processor_set_t pset_hint;
};
typedef struct task *task_t;

struct thread {
	task_t task;
	struct thread_group *tg;
	int base_pri;
	int sched_pri;
	processor_t bound_processor;
	processor_t last_processor;
	pset_id_t th_bound_pset_id;
};
typedef struct thread *thread_t;

#define PROCESSOR_NULL NULL
#define THREAD_NULL NULL

/* Global simulated XNU scheduler state */
static ml_topology_cpu_t g_topo_cpus[MAX_CPUS];
static ml_topology_cluster_t g_topo_clusters[MAX_CPU_CLUSTERS];
static ml_topology_info_t g_topo;
static struct processor g_procs[MAX_CPUS];
static processor_t processor_array[MAX_CPUS];
static processor_t processor_list = NULL;
static processor_t master_processor = NULL;
static struct processor_set g_psets[MAX_PSETS];
static processor_set_t pset_array[MAX_PSETS];
static struct pset_node pset_nodes[MAX_PSET_TYPES];
static pset_node_t sched_boot_pset_node = NULL;
static uint8_t sched_num_psets = 0;
static bool g_pset_mutexes_inited = false;

static processor_set_t ecore_set = NULL;
static processor_set_t pcore_set = NULL;
static sched_perfctl_class_policy_t sched_perfctl_policy_util = SCHED_PERFCTL_POLICY_DEFAULT;
static sched_perfctl_class_policy_t sched_perfctl_policy_bg = SCHED_PERFCTL_POLICY_DEFAULT;
static bool system_ecore_only = false;
static bool g_standard_topology = true;

static uint64_t sched_amp_allp_cluster_masks[SCHED_AMP_ALLP_MAX_PHYS_CLUSTERS];
static _Atomic uint32_t sched_amp_allp_cluster_count = 0;
static _Atomic uint32_t sched_amp_allp_cluster_rotor = 0;
static _Atomic bool sched_amp_allp_clusters_inited = false;

static inline int
bit_count(uint64_t mask)
{
	return __builtin_popcountll(mask);
}

static inline int
lsb_first(uint64_t mask)
{
	if (mask == 0) {
		return -1;
	}
	return __builtin_ctzll(mask);
}

static inline int
lsb_next(uint64_t mask, int prev)
{
	if (prev < 0) {
		return lsb_first(mask);
	}
	if (prev >= 63) {
		return -1;
	}
	return lsb_first(mask & (~0ULL << (prev + 1)));
}

static inline bool
bit_test(uint64_t mask, int bit)
{
	return (bit >= 0 && bit < 64) && ((mask & (1ULL << bit)) != 0);
}

static inline void
pset_lock(processor_set_t pset)
{
	assert(pset != NULL);
	assert(pthread_mutex_lock(&pset->mtx) == 0);
	assert(!pset->locked);
	pset->locked = true;
}

static inline void
pset_unlock(processor_set_t pset)
{
	assert(pset != NULL);
	assert(pset->locked);
	pset->locked = false;
	assert(pthread_mutex_unlock(&pset->mtx) == 0);
}

static inline pset_node_t
pset_node_for_pset_type(pset_type_t pset_type)
{
	assert(pset_type < MAX_PSET_TYPES);
	return &pset_nodes[pset_type];
}

static inline bool
pset_node_is_empty(pset_node_t node)
{
	return node->psets == NULL;
}

static inline uint64_t
pset_available_cpumap(processor_set_t pset)
{
	return (pset->cpu_state_map[PROCESSOR_IDLE] |
	        pset->cpu_state_map[PROCESSOR_DISPATCHING] |
	        pset->cpu_state_map[PROCESSOR_RUNNING]) &
	       pset->recommended_bitmask;
}

static inline bool
pset_is_recommended(processor_set_t pset)
{
	if (!pset) {
		return false;
	}
	return bit_count(pset_available_cpumap(pset)) > 0;
}

static inline bool
sched_all_cpus_offline(void)
{
	uint32_t total = 0;
	for (uint8_t i = 0; i < sched_num_psets; i++) {
		if (pset_array[i]) {
			total += pset_array[i]->online_processor_count;
		}
	}
	return total == 0;
}

/* ===== Exact behavioral implementation of 0056-x1e-sched-amp-allp-topology.patch ===== */

static bool
sched_amp_allp_active(void)
{
	return (ecore_set == NULL) && (pcore_set != NULL);
}

static void
sched_amp_allp_init_phys_clusters(void)
{
	if (atomic_exchange_explicit(&sched_amp_allp_clusters_inited, true, memory_order_acq_rel)) {
		return;
	}

	atomic_store_explicit(&sched_amp_allp_cluster_count, 0u, memory_order_release);
	atomic_store_explicit(&sched_amp_allp_cluster_rotor, 0u, memory_order_relaxed);
	for (uint32_t i = 0; i < SCHED_AMP_ALLP_MAX_PHYS_CLUSTERS; i++) {
		sched_amp_allp_cluster_masks[i] = 0;
	}

	if (!sched_amp_allp_active()) {
		return;
	}

	const ml_topology_info_t *topo = &g_topo;
	if (topo->cpus == NULL || topo->num_cpus == 0) {
		return;
	}

	uint32_t aff2_ids[SCHED_AMP_ALLP_MAX_PHYS_CLUSTERS];
	uint32_t nclusters = 0;
	for (unsigned int i = 0; i < topo->num_cpus; i++) {
		unsigned int cpu_id = topo->cpus[i].cpu_id;
		if (cpu_id >= MAX_CPUS || cpu_id >= 64) {
			continue;
		}
		uint32_t aff2 = (topo->cpus[i].phys_id >> 16) & 0xFFu;
		uint32_t slot = nclusters;
		for (uint32_t c = 0; c < nclusters; c++) {
			if (aff2_ids[c] == aff2) {
				slot = c;
				break;
			}
		}
		if (slot == nclusters) {
			if (slot >= SCHED_AMP_ALLP_MAX_PHYS_CLUSTERS) {
				continue;
			}
			aff2_ids[slot] = aff2;
			nclusters++;
		}
		sched_amp_allp_cluster_masks[slot] |= (1ULL << cpu_id);
	}
	atomic_store_explicit(&sched_amp_allp_cluster_count, nclusters, memory_order_release);
}

static bool
sched_amp_allp_cluster_overloaded(processor_set_t pset, int hint_cpu, uint64_t idle_map)
{
	if (!sched_amp_allp_active() || pset != pcore_set || hint_cpu < 0 || hint_cpu >= 64) {
		return false;
	}

	uint32_t nclusters = atomic_load_explicit(&sched_amp_allp_cluster_count, memory_order_acquire);
	if (nclusters <= 1) {
		return false;
	}

	uint64_t hint_bit = (1ULL << hint_cpu);
	int hint_cluster = -1;
	for (uint32_t c = 0; c < nclusters; c++) {
		if (sched_amp_allp_cluster_masks[c] & hint_bit) {
			hint_cluster = (int)c;
			break;
		}
	}
	if (hint_cluster < 0) {
		return false;
	}

	uint64_t active_map = pset->cpu_state_map[PROCESSOR_RUNNING] |
	    pset->cpu_state_map[PROCESSOR_DISPATCHING];
	int hint_active = bit_count(active_map & sched_amp_allp_cluster_masks[hint_cluster]);
	if (hint_active < 1) {
		return false;
	}

	for (uint32_t c = 0; c < nclusters; c++) {
		if ((int)c == hint_cluster) {
			continue;
		}
		uint64_t cmask = sched_amp_allp_cluster_masks[c];
		if ((idle_map & cmask) == 0) {
			continue;
		}
		int other_active = bit_count(active_map & cmask);
		if (other_active + 1 <= hint_active) {
			return true;
		}
	}

	return false;
}

static int
sched_amp_allp_choose_idle_cpu(processor_set_t pset, uint64_t idle_map)
{
	if (!sched_amp_allp_active() || pset != pcore_set || idle_map == 0) {
		return lsb_first(idle_map);
	}

	uint32_t nclusters = atomic_load_explicit(&sched_amp_allp_cluster_count, memory_order_acquire);
	if (nclusters <= 1) {
		return lsb_first(idle_map);
	}

	uint64_t active_map = pset->cpu_state_map[PROCESSOR_RUNNING] |
	    pset->cpu_state_map[PROCESSOR_DISPATCHING];
	uint32_t start = (atomic_load_explicit(&sched_amp_allp_cluster_rotor, memory_order_relaxed) + 1u) % nclusters;

	int best_cluster = -1;
	int best_active = MAX_CPUS + 1;
	uint64_t best_idle = 0;

	for (uint32_t off = 0; off < nclusters; off++) {
		uint32_t c = (start + off) % nclusters;
		uint64_t cmask = sched_amp_allp_cluster_masks[c];
		uint64_t cidle = idle_map & cmask;
		if (cidle == 0) {
			continue;
		}
		int cactive = bit_count(active_map & cmask);
		if (cactive < best_active) {
			best_active = cactive;
			best_cluster = (int)c;
			best_idle = cidle;
		}
	}

	if (best_cluster < 0) {
		return lsb_first(idle_map);
	}

	atomic_store_explicit(&sched_amp_allp_cluster_rotor, (uint32_t)best_cluster, memory_order_relaxed);
	return lsb_first(best_idle);
}

static unsigned int
ml_cpu_cache_sharing(unsigned int level, cluster_type_t cluster_type, bool include_all_cpu_types)
{
	(void)include_all_cpu_types;
	unsigned int cpu_number = 0;
	uint64_t cluster_types = 0;

	if (level == 0) {
		return g_topo.num_cpus;
	}
	if (level > 2) {
		return 0;
	}
	if (level == 1) {
		return 1;
	}

	cluster_types = BIT(cluster_type);
	const ml_topology_info_t *topo = &g_topo;

	if (level == 2 && cluster_type == CLUSTER_TYPE_P &&
	    topo->cluster_types == BIT(CLUSTER_TYPE_P) && topo->num_cpus > 0) {
		uint32_t first_aff2 = 0;
		bool have_first = false;
		for (unsigned int j = 0; j < topo->num_cpus; j++) {
			if (topo->cpus[j].cluster_type != CLUSTER_TYPE_P) {
				continue;
			}
			uint32_t aff2 = (topo->cpus[j].phys_id >> 16) & 0xFFu;
			if (!have_first) {
				first_aff2 = aff2;
				have_first = true;
			}
			if (aff2 == first_aff2) {
				cpu_number++;
			}
		}
		if (cpu_number > 0) {
			return cpu_number;
		}
	}

	for (unsigned int i = 0; i < topo->num_clusters; i++) {
		ml_topology_cluster_t *cluster = &topo->clusters[i];
		uint64_t found = BIT(cluster->cluster_type);
		if (bit_test(cluster_types, (int)cluster->cluster_type)) {
			for (unsigned int j = cluster->first_cpu_id; j < cluster->first_cpu_id + cluster->num_cpus; j++) {
				if (bit_test(cluster_types, (int)topo->cpus[j].cluster_type)) {
					cpu_number++;
					found |= BIT(topo->cpus[j].cluster_type);
				}
			}
		}
		cluster_types &= ~found;
		if (cluster_types == 0) {
			break;
		}
	}

	return cpu_number;
}

static cluster_type_t
cpu_type_for_perflevel(int perflevel)
{
	unsigned int cpu_types = g_topo.cluster_types;
	cluster_type_t order[MAX_CPU_TYPES] = { CLUSTER_TYPE_SMP, CLUSTER_TYPE_P, CLUSTER_TYPE_E };
	int ind = 0;
	for (int i = 0; i < MAX_CPU_TYPES; i++) {
		if ((1u << order[i]) & cpu_types) {
			if (ind == perflevel) {
				return order[i];
			}
			ind++;
		}
	}
	return CLUSTER_TYPE_SMP;
}

static pset_type_t
recommended_pset_type(thread_t thread)
{
	if (sched_amp_allp_active()) {
		return PSET_AMP_P;
	}

	if (thread == THREAD_NULL) {
		return PSET_AMP_E;
	}

	if (thread->task && thread->task->use_pset_hint && thread->task->pset_hint) {
		return thread->task->pset_hint->pset_type;
	}

	if (system_ecore_only) {
		return PSET_AMP_E;
	}

	if (thread->th_bound_pset_id != THREAD_BOUND_PSET_NONE) {
		return pset_array[thread->th_bound_pset_id]->pset_type;
	}

	if (thread->base_pri <= MAXPRI_THROTTLE) {
		if (sched_perfctl_policy_bg != SCHED_PERFCTL_POLICY_FOLLOW_GROUP) {
			return PSET_AMP_E;
		}
	} else if (thread->base_pri <= BASEPRI_UTILITY) {
		if (sched_perfctl_policy_util != SCHED_PERFCTL_POLICY_FOLLOW_GROUP) {
			return PSET_AMP_E;
		}
	}

	cluster_type_t rec = thread->tg ? thread->tg->recommendation : CLUSTER_TYPE_SMP;
	switch (rec) {
	case CLUSTER_TYPE_SMP:
	default:
		if (thread->task && thread->task->is_kernel) {
			return PSET_AMP_E;
		}
		return PSET_AMP_P;
	case CLUSTER_TYPE_E:
		return PSET_AMP_E;
	case CLUSTER_TYPE_P:
		return PSET_AMP_P;
	}
}

static uint32_t
sched_amp_qos_max_parallelism(int qos, uint64_t options)
{
	uint32_t ecount = ecore_set ? ecore_set->cpu_set_count : 0;
	uint32_t pcount = pcore_set ? pcore_set->cpu_set_count : 0;

	uint32_t ecluster_count = ecount ? 1 : 0;
	uint32_t pcluster_count = pcount ? 1 : 0;
	uint32_t eff_ecount = ecount ? ecount : pcount;
	uint32_t eff_ecluster_count = ecluster_count ? ecluster_count : pcluster_count;

	if (options & QOS_PARALLELISM_REALTIME) {
		uint32_t rt_count = pcount ? pcount : ecount;
		uint32_t rt_cluster_count = pcluster_count ? pcluster_count : ecluster_count;
		return (options & QOS_PARALLELISM_CLUSTER_SHARED_RESOURCE) ? rt_cluster_count : rt_count;
	}

	switch (qos) {
	case THREAD_QOS_UTILITY:
		if (sched_perfctl_policy_util == SCHED_PERFCTL_POLICY_DEFAULT) {
			return (options & QOS_PARALLELISM_CLUSTER_SHARED_RESOURCE) ? eff_ecluster_count : eff_ecount;
		} else {
			return (options & QOS_PARALLELISM_CLUSTER_SHARED_RESOURCE) ? (ecluster_count + pcluster_count) : (ecount + pcount);
		}
	case THREAD_QOS_BACKGROUND:
	case THREAD_QOS_MAINTENANCE:
		if (sched_perfctl_policy_bg == SCHED_PERFCTL_POLICY_DEFAULT) {
			return (options & QOS_PARALLELISM_CLUSTER_SHARED_RESOURCE) ? eff_ecluster_count : eff_ecount;
		} else {
			return (options & QOS_PARALLELISM_CLUSTER_SHARED_RESOURCE) ? (ecluster_count + pcluster_count) : (ecount + pcount);
		}
	default:
		return (options & QOS_PARALLELISM_CLUSTER_SHARED_RESOURCE) ? (ecluster_count + pcluster_count) : (ecount + pcount);
	}
}

static pset_node_t
sched_amp_choose_node(thread_t thread)
{
	pset_type_t pset_type = (recommended_pset_type(thread) == PSET_AMP_P) ? PSET_AMP_P : PSET_AMP_E;
	pset_node_t node = pset_node_for_pset_type(pset_type);
	return ((node != NULL) && (node->pset_map != 0)) ? node : sched_boot_pset_node;
}

static bool
pcores_recommended(thread_t thread)
{
	if (!pcore_set) {
		return false;
	}
	if (pcore_set->online_processor_count == 0) {
		return false;
	}
	if (!pset_is_recommended(ecore_set)) {
		return true;
	}
	if (recommended_pset_type(thread) == PSET_AMP_E) {
		return false;
	}
	return pset_is_recommended(pcore_set);
}

static bool
sched_amp_thread_avoid_processor(processor_t processor, thread_t thread)
{
	if (processor->processor_set->pset_type == PSET_AMP_E) {
		if (pcores_recommended(thread)) {
			return true;
		}
	} else if (processor->processor_set->pset_type == PSET_AMP_P) {
		if (ecore_set != NULL && !pcores_recommended(thread)) {
			return true;
		}
	}
	return false;
}

static bool
sched_amp_thread_eligible_for_pset(thread_t thread, processor_set_t pset)
{
	if (sched_amp_allp_active()) {
		return pset->pset_type == PSET_AMP_P;
	}
	if (recommended_pset_type(thread) == PSET_AMP_P) {
		return true;
	} else {
		return pset->pset_type == PSET_AMP_E;
	}
}

static bool
should_spill_to_ecores(processor_set_t nset, thread_t thread)
{
	if (nset->pset_type == PSET_AMP_E) {
		return false;
	}
	if (!pset_is_recommended(ecore_set) || !pcore_set) {
		return false;
	}
	if (thread->th_bound_pset_id == pcore_set->pset_id) {
		return false;
	}
	if (thread->sched_pri >= BASEPRI_RTQUEUES) {
		return false;
	}
	if ((nset->recommended_bitmask & nset->cpu_state_map[PROCESSOR_IDLE]) != 0) {
		return false;
	}
	return true;
}

static bool
sched_amp_steal_thread_enabled(processor_set_t pset)
{
	return (pset->pset_type == PSET_AMP_E) && (pcore_set != NULL) && (pcore_set->online_processor_count > 0);
}

static bool
sched_amp_balance(processor_t cprocessor, processor_set_t cpset)
{
	pset_unlock(cpset);
	if (!ecore_set || cpset->pset_type == PSET_AMP_E || !cprocessor->is_recommended) {
		return false;
	}
	return true;
}

static bool
sched_amp_thread_should_yield(processor_t processor, thread_t thread)
{
	if (processor->processor_set->pset_runq.count > 0 || processor->runq.count > 0) {
		return true;
	}
	if ((processor->processor_set->pset_type == PSET_AMP_E) && (recommended_pset_type(thread) == PSET_AMP_P)) {
		return pcore_set && pcore_set->pset_runq.count > 0;
	}
	return false;
}

static int
sched_amp_spill_pri_probe(processor_t processor)
{
	processor_set_t pset = processor->processor_set;
	if (ecore_set != NULL && pcore_set != NULL && pset == ecore_set &&
	    bit_test(pset->pending_spill_cpu_mask, processor->cpu_id)) {
		return pcore_set->pset_runq.highq;
	}
	return -1;
}

/* Exact model of sched_iterate_psets_ordered() + sched_rt_choose_processor() */
typedef struct {
	int spis_search_index;
	pset_id_t spis_pset_id;
} sched_pset_iterate_state_t;

static bool
sched_iterate_psets_ordered_model(processor_set_t starting_pset, uint64_t candidate_map,
    sched_pset_iterate_state_t *istate)
{
	if (candidate_map == 0) {
		istate->spis_pset_id = PSET_ID_INVALID;
		return false;
	}
	while (istate->spis_search_index < (int)sched_num_psets - 1) {
		int pset_id;
		if (istate->spis_search_index == -1) {
			pset_id = starting_pset->pset_id;
		} else {
			break; /* spill order empty on sched_amp */
		}
		istate->spis_search_index++;
		if (bit_test(candidate_map, pset_id)) {
			istate->spis_pset_id = (pset_id_t)pset_id;
			return true;
		}
	}
	istate->spis_pset_id = PSET_ID_INVALID;
	return false;
}

static processor_t
sched_rt_choose_processor_model(processor_set_t starting_pset, processor_t hint, thread_t thread)
{
	assert(thread->sched_pri >= BASEPRI_RTQUEUES);
	if (hint != PROCESSOR_NULL && hint->processor_set == starting_pset &&
	    hint->is_recommended && hint->state == PROCESSOR_IDLE) {
		return hint;
	}
	sched_pset_iterate_state_t istate = { .spis_search_index = -1, .spis_pset_id = PSET_ID_INVALID };
	while (sched_iterate_psets_ordered_model(starting_pset, ~0ULL, &istate)) {
		processor_set_t nset = pset_array[istate.spis_pset_id];
		if (!nset) {
			continue;
		}
		int cpuid = lsb_first(nset->cpu_state_map[PROCESSOR_IDLE] & nset->recommended_bitmask);
		if (cpuid >= 0) {
			return processor_array[cpuid];
		}
	}
	int cpuid = lsb_first(pset_available_cpumap(starting_pset));
	if (cpuid < 0) {
		pset_unlock(starting_pset);
		return PROCESSOR_NULL;
	}
	return processor_array[cpuid];
}

static processor_t
choose_processor_model(processor_set_t pset, processor_t processor, thread_t thread, bool use_0056)
{
	if (processor != PROCESSOR_NULL) {
		if (processor->processor_set != pset || !processor->is_recommended) {
			processor = PROCESSOR_NULL;
		} else if (processor->state == PROCESSOR_IDLE) {
			uint64_t idle_map = (pset->cpu_state_map[PROCESSOR_IDLE] & pset->recommended_bitmask);
			uint64_t non_avoided_idle_map = idle_map & ~pset->perfcontrol_cpu_migration_bitmask;
			if (!(bit_test(pset->perfcontrol_cpu_migration_bitmask, processor->cpu_id) && non_avoided_idle_map != 0)) {
				if (use_0056 && thread->sched_pri < BASEPRI_RTQUEUES &&
				    sched_amp_allp_cluster_overloaded(pset, processor->cpu_id, idle_map)) {
					processor = PROCESSOR_NULL;
				} else {
					return processor;
				}
			} else {
				processor = PROCESSOR_NULL;
			}
		} else if (processor->state != PROCESSOR_RUNNING && processor->state != PROCESSOR_DISPATCHING) {
			processor = PROCESSOR_NULL;
		}
	}

	if (thread->sched_pri >= BASEPRI_RTQUEUES) {
		return sched_rt_choose_processor_model(pset, processor, thread);
	}

	uint64_t idle_map = (pset->cpu_state_map[PROCESSOR_IDLE] & pset->recommended_bitmask);
	uint64_t preferred_idle_map = idle_map & pset->perfcontrol_cpu_preferred_bitmask;
	int cpuid = lsb_next(preferred_idle_map, pset->cpu_preferred_last_chosen);
	if (cpuid < 0) {
		cpuid = lsb_first(preferred_idle_map);
	}
	if (cpuid >= 0) {
		pset->cpu_preferred_last_chosen = cpuid;
		return processor_array[cpuid];
	}

	cpuid = use_0056 ? sched_amp_allp_choose_idle_cpu(pset, idle_map) : lsb_first(idle_map);
	if (cpuid >= 0) {
		return processor_array[cpuid];
	}

	uint64_t avail = pset_available_cpumap(pset);
	cpuid = lsb_first(avail);
	if (cpuid >= 0) {
		return processor_array[cpuid];
	}
	pset_unlock(pset);
	return PROCESSOR_NULL;
}

static processor_t
sched_amp_choose_processor(processor_set_t pset, processor_t processor, thread_t thread)
{
	assert(thread->bound_processor == PROCESSOR_NULL);
	processor_set_t nset = pset;
	bool choose_pcores = pcores_recommended(thread);

	if (choose_pcores && (pset->pset_type != PSET_AMP_P)) {
		if (pcore_set == NULL) {
			pset_unlock(pset);
			return PROCESSOR_NULL;
		}
		nset = pcore_set;
	} else if (!choose_pcores && (pset->pset_type != PSET_AMP_E)) {
		if (ecore_set == NULL) {
			pset_unlock(pset);
			return PROCESSOR_NULL;
		}
		nset = ecore_set;
	}

	if (nset != pset) {
		pset_unlock(pset);
		pset_lock(nset);
	}

	if (!pset_is_recommended(nset)) {
		pset_unlock(nset);
		return PROCESSOR_NULL;
	}

	return choose_processor_model(nset, processor, thread, true);
}

/* Exact model of thread_setrun() unbound selection + all-offline fallback */
static processor_t
thread_setrun_select_model(thread_t thread, processor_t hint)
{
	processor_t chosen = PROCESSOR_NULL;
	for (int retry = 0; retry <= 3; retry++) {
		pset_node_t node = sched_amp_choose_node(thread);
		processor_set_t start_pset = node->psets;
		assert(start_pset != NULL);
		pset_lock(start_pset);
		chosen = sched_amp_choose_processor(start_pset, hint, thread);
		if (chosen != PROCESSOR_NULL) {
			return chosen; /* caller holds chosen->processor_set lock */
		}
	}
	if (sched_all_cpus_offline()) {
		chosen = master_processor;
		pset_lock(chosen->processor_set);
		assert(chosen->state != PROCESSOR_OFF_LINE && chosen->is_recommended);
		return chosen;
	}
	chosen = master_processor;
	pset_lock(chosen->processor_set);
	return chosen;
}

static void
sched_amp_cpu_init_completed(void)
{
	if (!g_standard_topology) {
		return;
	}

	assert(pset_array[0] != NULL);
	assert(ecore_set != NULL || pcore_set != NULL);

	if (ecore_set != NULL && pcore_set != NULL) {
		assert(pset_array[1] != NULL);
		if (pset_array[0] == ecore_set) {
			assert(pset_array[1] == pcore_set);
		} else {
			assert(pset_array[0] == pcore_set);
			assert(pset_array[1] == ecore_set);
		}
	} else {
		assert(pset_array[1] == NULL);
		assert(pset_array[0] == (pcore_set != NULL ? pcore_set : ecore_set));
	}

	for (processor_t p = processor_list; p != NULL; p = p->processor_list) {
		processor_set_t pset = p->processor_set;
		assert(p == processor_array[p->cpu_id]);
		assert(pset->pset_type != MAX_PSET_TYPES);
		if (pset->pset_type == PSET_AMP_E) {
			assert(pset == ecore_set);
		} else {
			assert(pset->pset_type == PSET_AMP_P);
			assert(pset == pcore_set);
		}
	}
}

static int
thread_soft_bind_pset_type(thread_t thread, char pset_type_char)
{
	thread->th_bound_pset_id = THREAD_BOUND_PSET_NONE;
	pset_type_t pset_type;
	if (pset_type_char == 'E' || pset_type_char == 'e') {
		pset_type = PSET_AMP_E;
	} else if (pset_type_char == 'P' || pset_type_char == 'p') {
		pset_type = PSET_AMP_P;
	} else {
		return KERN_INVALID_ARGUMENT;
	}
	pset_node_t bind_node = pset_node_for_pset_type(pset_type);
	if (!pset_node_is_empty(bind_node)) {
		thread->th_bound_pset_id = bind_node->psets->pset_id;
		return KERN_SUCCESS;
	}
	return KERN_INVALID_ARGUMENT;
}

static int
thread_soft_bind_pset_id(thread_t thread, pset_id_t pset_id, uint32_t options)
{
	if (pset_id == THREAD_BOUND_PSET_NONE) {
		options |= THREAD_UNBIND;
	}
	if (options & THREAD_UNBIND) {
		thread->th_bound_pset_id = THREAD_BOUND_PSET_NONE;
		return KERN_SUCCESS;
	}
	if (pset_id >= sched_num_psets) {
		return KERN_INVALID_VALUE;
	}
	processor_set_t pset = pset_array[pset_id];
	if (pset == NULL) {
		return KERN_FAILURE;
	}
	if ((options & THREAD_BIND_ELIGIBLE_ONLY) && !sched_amp_thread_eligible_for_pset(thread, pset)) {
		return KERN_INVALID_POLICY;
	}
	thread->th_bound_pset_id = pset_id;
	return KERN_SUCCESS;
}

/* ===== Topology & Boot Setup Helpers ===== */

static void
reset_state(void)
{
	if (g_pset_mutexes_inited) {
		for (int i = 0; i < MAX_PSETS; i++) {
			pthread_mutex_destroy(&g_psets[i].mtx);
		}
		g_pset_mutexes_inited = false;
	}
	memset(g_topo_cpus, 0, sizeof(g_topo_cpus));
	memset(g_topo_clusters, 0, sizeof(g_topo_clusters));
	memset(&g_topo, 0, sizeof(g_topo));
	memset(g_procs, 0, sizeof(g_procs));
	memset(processor_array, 0, sizeof(processor_array));
	processor_list = NULL;
	master_processor = NULL;
	memset(g_psets, 0, sizeof(g_psets));
	for (int i = 0; i < MAX_PSETS; i++) {
		assert(pthread_mutex_init(&g_psets[i].mtx, NULL) == 0);
	}
	g_pset_mutexes_inited = true;
	memset(pset_array, 0, sizeof(pset_array));
	memset(pset_nodes, 0, sizeof(pset_nodes));
	sched_boot_pset_node = NULL;
	sched_num_psets = 0;
	ecore_set = NULL;
	pcore_set = NULL;
	sched_perfctl_policy_util = SCHED_PERFCTL_POLICY_DEFAULT;
	sched_perfctl_policy_bg = SCHED_PERFCTL_POLICY_DEFAULT;
	system_ecore_only = false;
	g_standard_topology = true;
	memset(sched_amp_allp_cluster_masks, 0, sizeof(sched_amp_allp_cluster_masks));
	atomic_store_explicit(&sched_amp_allp_cluster_count, 0u, memory_order_relaxed);
	atomic_store_explicit(&sched_amp_allp_cluster_rotor, 0u, memory_order_relaxed);
	atomic_store_explicit(&sched_amp_allp_clusters_inited, false, memory_order_relaxed);
}

/*
 * Faithfully models ml_parse_cpu_topology() (!HAS_CLUSTER) + processor_bootstrap()
 * + sched_init() (including 0056's single-threaded call to sched_amp_allp_init_phys_clusters()).
 * Deliberately does NOT call sched_amp_cpu_init_completed(), matching real X1E boot!
 */
static void
setup_topology_boot(const uint32_t *mpidrs, const cluster_type_t *types, unsigned int ncpus)
{
	reset_state();
	g_topo.num_cpus = ncpus;
	g_topo.cpus = g_topo_cpus;
	g_topo.clusters = g_topo_clusters;

	int phys_to_logical[2] = { -1, -1 };
	uint64_t type_masks[MAX_PSET_TYPES] = {0, 0};

	for (unsigned int i = 0; i < ncpus; i++) {
		g_topo_cpus[i].cpu_id = i;
		g_topo_cpus[i].phys_id = mpidrs[i];
		g_topo_cpus[i].cluster_type = types[i];
		g_topo.cluster_type_num_cpus[types[i]]++;

		/* Exact !HAS_CLUSTER mapping from machine_routines.c:1254 */
		unsigned int phys_cid = (types[i] == CLUSTER_TYPE_P) ? 1u : 0u;
		if (phys_to_logical[phys_cid] == -1) {
			unsigned int lcid = g_topo.num_clusters++;
			assert(lcid < MAX_CPU_CLUSTERS);
			phys_to_logical[phys_cid] = (int)lcid;
			g_topo.cluster_types |= (1u << types[i]);
			g_topo_clusters[lcid].cluster_id = lcid;
			g_topo_clusters[lcid].cluster_type = types[i];
			g_topo_clusters[lcid].first_cpu_id = i;
			g_topo.cluster_type_num_clusters[types[i]]++;
		}
		unsigned int lcid = (unsigned int)phys_to_logical[phys_cid];
		g_topo_cpus[i].cluster_id = lcid;
		g_topo_clusters[lcid].num_cpus++;
		g_topo_clusters[lcid].cpu_mask |= (1ULL << i);

		pset_type_t pt = (types[i] == CLUSTER_TYPE_P) ? PSET_AMP_P : PSET_AMP_E;
		type_masks[pt] |= (1ULL << i);
	}

	/* processor_bootstrap() + sched_init() */
	pset_type_t boot_pt = (types[0] == CLUSTER_TYPE_P) ? PSET_AMP_P : PSET_AMP_E;
	pset_type_t order[2] = { boot_pt, (boot_pt == PSET_AMP_P) ? PSET_AMP_E : PSET_AMP_P };

	for (int k = 0; k < 2; k++) {
		pset_type_t pt = order[k];
		if (type_masks[pt] == 0) {
			continue;
		}
		pset_id_t pid = sched_num_psets++;
		processor_set_t pset = &g_psets[pid];
		pset->pset_id = pid;
		pset->pset_type = pt;
		pset->cpu_bitmask = type_masks[pt];
		pset->recommended_bitmask = type_masks[pt];
		pset->cpu_state_map[PROCESSOR_IDLE] = type_masks[pt];
		pset->cpu_set_count = (uint32_t)bit_count(type_masks[pt]);
		pset->online_processor_count = pset->cpu_set_count;
		pset->cpu_preferred_last_chosen = -1;
		pset->node = &pset_nodes[pt];
		pset_array[pid] = pset;

		pset_nodes[pt].pset_type = pt;
		pset_nodes[pt].psets = pset;
		pset_nodes[pt].pset_map = (1ULL << pid);

		if (pt == PSET_AMP_P) {
			pcore_set = pset;
		} else {
			ecore_set = pset;
		}
	}
	sched_boot_pset_node = &pset_nodes[boot_pt];

	/* 0056: called once at end of sched_init() BEFORE secondary CPUs start */
	sched_amp_allp_init_phys_clusters();

	processor_t tail = NULL;
	for (unsigned int i = 0; i < ncpus; i++) {
		pset_type_t pt = (types[i] == CLUSTER_TYPE_P) ? PSET_AMP_P : PSET_AMP_E;
		processor_t p = &g_procs[i];
		p->cpu_id = (int)i;
		p->processor_set = (pt == PSET_AMP_P) ? pcore_set : ecore_set;
		p->state = PROCESSOR_IDLE;
		p->is_recommended = true;
		p->current_pri = 0;
		p->current_recommended_pset_type = MAX_PSET_TYPES;
		processor_array[i] = p;
		if (!processor_list) {
			processor_list = p;
		} else {
			tail->processor_list = p;
		}
		tail = p;
	}
	master_processor = processor_array[0];
}

static void
setup_12p_boot(void)
{
	static const uint32_t mpidrs[12] = {
		0x00000, 0x00100, 0x00200, 0x00300,
		0x10000, 0x10100, 0x10200, 0x10300,
		0x20000, 0x20100, 0x20200, 0x20300,
	};
	cluster_type_t types[12];
	for (int i = 0; i < 12; i++) {
		types[i] = CLUSTER_TYPE_P;
	}
	setup_topology_boot(mpidrs, types, 12);
}

static void
setup_8p4e_boot(void)
{
	static const uint32_t mpidrs[12] = {
		0x00000, 0x00100, 0x00200, 0x00300,
		0x10000, 0x10100, 0x10200, 0x10300,
		0x20000, 0x20100, 0x20200, 0x20300,
	};
	cluster_type_t types[12];
	for (int i = 0; i < 8; i++) {
		types[i] = CLUSTER_TYPE_P;
	}
	for (int i = 8; i < 12; i++) {
		types[i] = CLUSTER_TYPE_E;
	}
	setup_topology_boot(mpidrs, types, 12);
}

static void
set_cpu_state(int cpuid, processor_state_t st)
{
	processor_t p = processor_array[cpuid];
	processor_set_t pset = p->processor_set;
	pset->cpu_state_map[p->state] &= ~(1ULL << cpuid);
	p->state = st;
	pset->cpu_state_map[st] |= (1ULL << cpuid);
}

/* ===== Test Cases ===== */

/* Early-boot regression test: X1E boot never calls ml_cpu_init_completed() */
static void
test_boot_without_cpu_init_completed(void)
{
	struct task user_task = { .is_kernel = false };
	struct thread_group tg_p = { .recommendation = CLUSTER_TYPE_P };
	struct thread th_fg = {
		.task = &user_task, .tg = &tg_p,
		.base_pri = BASEPRI_FOREGROUND, .sched_pri = BASEPRI_FOREGROUND,
		.th_bound_pset_id = THREAD_BOUND_PSET_NONE,
	};

	setup_12p_boot(); /* Does NOT call sched_amp_cpu_init_completed() */
	assert(sched_amp_allp_active());
	assert(atomic_load(&sched_amp_allp_cluster_count) == 3);
	assert(sched_amp_allp_cluster_masks[0] == 0x00FULL);
	assert(sched_amp_allp_cluster_masks[1] == 0x0F0ULL);
	assert(sched_amp_allp_cluster_masks[2] == 0xF00ULL);

	/* 1,000 x 4-thread desktop bursts right after boot: must NOT pile onto C0 */
	int burst_counts[3] = {0, 0, 0};
	for (int round = 0; round < 1000; round++) {
		int picked[4];
		for (int t = 0; t < 4; t++) {
			pset_lock(pcore_set);
			processor_t p = sched_amp_choose_processor(pcore_set, PROCESSOR_NULL, &th_fg);
			assert(p != PROCESSOR_NULL);
			set_cpu_state(p->cpu_id, PROCESSOR_RUNNING);
			pset_unlock(pcore_set);
			picked[t] = p->cpu_id;
			burst_counts[p->cpu_id / 4]++;
		}
		for (int t = 0; t < 4; t++) {
			set_cpu_state(picked[t], PROCESSOR_IDLE);
		}
	}
	assert(burst_counts[0] >= 1300 && burst_counts[1] >= 1300 && burst_counts[2] >= 1300);
	assert(burst_counts[0] + burst_counts[1] + burst_counts[2] == 4000);

	/* Calling sched_amp_cpu_init_completed() later on first deep sleep is also safe */
	sched_amp_cpu_init_completed();
	assert(atomic_load(&sched_amp_allp_cluster_count) == 3);

	printf("[PASS] test_boot_without_cpu_init_completed (C0=%d C1=%d C2=%d)\n",
	    burst_counts[0], burst_counts[1], burst_counts[2]);
}

static void
test_boot_init_and_assertions(void)
{
	setup_12p_boot();
	assert(ecore_set == NULL);
	assert(pcore_set == pset_array[0]);
	assert(pset_array[1] == NULL);
	sched_amp_cpu_init_completed();

	setup_8p4e_boot();
	assert(ecore_set == pset_array[1]);
	assert(pcore_set == pset_array[0]);
	assert(!sched_amp_allp_active());
	assert(atomic_load(&sched_amp_allp_cluster_count) == 0);
	sched_amp_cpu_init_completed();

	/* All-E homogeneous topology */
	static const uint32_t mpidrs_4e[4] = { 0x00000, 0x00100, 0x00200, 0x00300 };
	static const cluster_type_t types_4e[4] = {
		CLUSTER_TYPE_E, CLUSTER_TYPE_E, CLUSTER_TYPE_E, CLUSTER_TYPE_E
	};
	setup_topology_boot(mpidrs_4e, types_4e, 4);
	assert(pcore_set == NULL && ecore_set == pset_array[0]);
	assert(!sched_amp_allp_active());
	sched_amp_cpu_init_completed();

	/* Non-standard topology (cpus=N) */
	setup_12p_boot();
	g_standard_topology = false;
	sched_amp_cpu_init_completed();
	assert(atomic_load(&sched_amp_allp_cluster_count) == 3);

	printf("[PASS] test_boot_init_and_assertions\n");
}

/* L2 cache sharing regression test: hw.perflevel0.cpusperl2 & hw.cacheconfig[2] == 4 on 12P, untouched on 8P+4E */
static void
test_l2_cache_sharing_and_perflevels(void)
{
	/* 12P: 1 perflevel, cpusperl2 == 4, cacheconfig[2] == 4 */
	setup_12p_boot();
	int n_perflevels = __builtin_popcount(g_topo.cluster_types);
	assert(n_perflevels == 1);
	assert(cpu_type_for_perflevel(0) == CLUSTER_TYPE_P);
	assert(ml_cpu_cache_sharing(0, CLUSTER_TYPE_P, false) == 12);
	assert(ml_cpu_cache_sharing(1, CLUSTER_TYPE_P, false) == 1);
	assert(ml_cpu_cache_sharing(2, CLUSTER_TYPE_P, false) == 4);
	assert(ml_cpu_cache_sharing(3, CLUSTER_TYPE_P, false) == 0);
	/* hw.cacheconfig[2] uses min_perflevel_cluster_type */
	cluster_type_t min_pl = cpu_type_for_perflevel(n_perflevels - 1);
	assert(ml_cpu_cache_sharing(2, min_pl, true) == 4);

	/* 12P with cpus=2 boot-arg: only 2 CPUs in Aff2=0 -> cpusperl2 == 2 */
	static const uint32_t mpidrs_2p[2] = { 0x00000, 0x00100 };
	static const cluster_type_t types_2p[2] = { CLUSTER_TYPE_P, CLUSTER_TYPE_P };
	setup_topology_boot(mpidrs_2p, types_2p, 2);
	assert(ml_cpu_cache_sharing(2, CLUSTER_TYPE_P, false) == 2);

	/* 8P+4E: strict zero regression (nperflevels=2, perflevel0=8, perflevel1=4, cacheconfig[2]=4) */
	setup_8p4e_boot();
	n_perflevels = __builtin_popcount(g_topo.cluster_types);
	assert(n_perflevels == 2);
	assert(cpu_type_for_perflevel(0) == CLUSTER_TYPE_P);
	assert(cpu_type_for_perflevel(1) == CLUSTER_TYPE_E);
	assert(ml_cpu_cache_sharing(2, CLUSTER_TYPE_P, false) == 8);
	assert(ml_cpu_cache_sharing(2, CLUSTER_TYPE_E, false) == 4);
	min_pl = cpu_type_for_perflevel(n_perflevels - 1);
	assert(min_pl == CLUSTER_TYPE_E);
	assert(ml_cpu_cache_sharing(2, min_pl, true) == 4);

	printf("[PASS] test_l2_cache_sharing_and_perflevels\n");
}

static void
test_qos_max_parallelism_all_policies(void)
{
	const int all_qos[7] = {
		THREAD_QOS_UNSPECIFIED,
		THREAD_QOS_MAINTENANCE,
		THREAD_QOS_BACKGROUND,
		THREAD_QOS_UTILITY,
		THREAD_QOS_DEFAULT,
		THREAD_QOS_USER_INITIATED,
		THREAD_QOS_USER_INTERACTIVE,
	};
	const sched_perfctl_class_policy_t policies[3] = {
		SCHED_PERFCTL_POLICY_DEFAULT,
		SCHED_PERFCTL_POLICY_RESTRICT_E,
		SCHED_PERFCTL_POLICY_FOLLOW_GROUP,
	};

	/* 12P: ALL 7 QoS x ALL 3 policies (incl. RESTRICT_E) x ALL options -> never 0 */
	setup_12p_boot();
	for (int pol = 0; pol < 3; pol++) {
		sched_perfctl_policy_util = policies[pol];
		sched_perfctl_policy_bg = policies[pol];
		for (int i = 0; i < 7; i++) {
			assert(sched_amp_qos_max_parallelism(all_qos[i], QOS_PARALLELISM_COUNT_LOGICAL) == 12);
			assert(sched_amp_qos_max_parallelism(all_qos[i], QOS_PARALLELISM_CLUSTER_SHARED_RESOURCE) == 1);
			assert(sched_amp_qos_max_parallelism(all_qos[i], QOS_PARALLELISM_REALTIME) == 12);
			assert(sched_amp_qos_max_parallelism(all_qos[i], QOS_PARALLELISM_REALTIME | QOS_PARALLELISM_CLUSTER_SHARED_RESOURCE) == 1);
		}
	}

	/* 8P+4E: exact stock Apple values across all 3 policies */
	setup_8p4e_boot();
	sched_perfctl_policy_util = SCHED_PERFCTL_POLICY_DEFAULT;
	sched_perfctl_policy_bg = SCHED_PERFCTL_POLICY_DEFAULT;
	assert(sched_amp_qos_max_parallelism(THREAD_QOS_MAINTENANCE, QOS_PARALLELISM_COUNT_LOGICAL) == 4);
	assert(sched_amp_qos_max_parallelism(THREAD_QOS_BACKGROUND, QOS_PARALLELISM_COUNT_LOGICAL) == 4);
	assert(sched_amp_qos_max_parallelism(THREAD_QOS_UTILITY, QOS_PARALLELISM_COUNT_LOGICAL) == 4);
	assert(sched_amp_qos_max_parallelism(THREAD_QOS_UTILITY, QOS_PARALLELISM_CLUSTER_SHARED_RESOURCE) == 1);
	assert(sched_amp_qos_max_parallelism(THREAD_QOS_DEFAULT, QOS_PARALLELISM_COUNT_LOGICAL) == 12);
	assert(sched_amp_qos_max_parallelism(THREAD_QOS_USER_INTERACTIVE, QOS_PARALLELISM_CLUSTER_SHARED_RESOURCE) == 2);
	assert(sched_amp_qos_max_parallelism(THREAD_QOS_DEFAULT, QOS_PARALLELISM_REALTIME) == 8);

	/* Under RESTRICT_E / FOLLOW_GROUP (non-DEFAULT), stock XNU returns ecount + pcount */
	for (int pol = 1; pol < 3; pol++) {
		sched_perfctl_policy_util = policies[pol];
		sched_perfctl_policy_bg = policies[pol];
		assert(sched_amp_qos_max_parallelism(THREAD_QOS_UTILITY, QOS_PARALLELISM_COUNT_LOGICAL) == 12);
		assert(sched_amp_qos_max_parallelism(THREAD_QOS_BACKGROUND, QOS_PARALLELISM_COUNT_LOGICAL) == 12);
		assert(sched_amp_qos_max_parallelism(THREAD_QOS_MAINTENANCE, QOS_PARALLELISM_CLUSTER_SHARED_RESOURCE) == 2);
	}

	/* All-E fallback for REALTIME */
	static const uint32_t mpidrs_4e[4] = { 0x00000, 0x00100, 0x00200, 0x00300 };
	static const cluster_type_t types_4e[4] = {
		CLUSTER_TYPE_E, CLUSTER_TYPE_E, CLUSTER_TYPE_E, CLUSTER_TYPE_E
	};
	setup_topology_boot(mpidrs_4e, types_4e, 4);
	assert(sched_amp_qos_max_parallelism(THREAD_QOS_DEFAULT, QOS_PARALLELISM_REALTIME) == 4);
	assert(sched_amp_qos_max_parallelism(THREAD_QOS_DEFAULT, QOS_PARALLELISM_REALTIME | QOS_PARALLELISM_CLUSTER_SHARED_RESOURCE) == 1);

	printf("[PASS] test_qos_max_parallelism_all_policies\n");
}

static void
test_recommended_node_eligibility_and_binding(void)
{
	struct task user_task = { .is_kernel = false };
	struct task kern_task = { .is_kernel = true };
	struct thread_group tg_e = { .recommendation = CLUSTER_TYPE_E };
	struct thread_group tg_p = { .recommendation = CLUSTER_TYPE_P };
	struct thread_group tg_smp = { .recommendation = CLUSTER_TYPE_SMP };

	struct thread th_bg = { .task = &user_task, .tg = &tg_e, .base_pri = MAXPRI_THROTTLE, .sched_pri = MAXPRI_THROTTLE, .th_bound_pset_id = THREAD_BOUND_PSET_NONE };
	struct thread th_util = { .task = &user_task, .tg = &tg_smp, .base_pri = BASEPRI_UTILITY, .sched_pri = BASEPRI_UTILITY, .th_bound_pset_id = THREAD_BOUND_PSET_NONE };
	struct thread th_kern = { .task = &kern_task, .tg = &tg_smp, .base_pri = BASEPRI_DEFAULT, .sched_pri = BASEPRI_DEFAULT, .th_bound_pset_id = THREAD_BOUND_PSET_NONE };
	struct thread th_ui = { .task = &user_task, .tg = &tg_p, .base_pri = BASEPRI_FOREGROUND, .sched_pri = BASEPRI_FOREGROUND, .th_bound_pset_id = THREAD_BOUND_PSET_NONE };

	setup_12p_boot();
	system_ecore_only = true;
	assert(recommended_pset_type(THREAD_NULL) == PSET_AMP_P);
	assert(recommended_pset_type(&th_bg) == PSET_AMP_P);
	assert(recommended_pset_type(&th_util) == PSET_AMP_P);
	assert(recommended_pset_type(&th_kern) == PSET_AMP_P);
	assert(recommended_pset_type(&th_ui) == PSET_AMP_P);
	system_ecore_only = false;

	assert(sched_amp_choose_node(&th_bg) == &pset_nodes[PSET_AMP_P]);
	assert(sched_amp_choose_node(&th_util) == &pset_nodes[PSET_AMP_P]);
	assert(sched_amp_choose_node(&th_kern) == &pset_nodes[PSET_AMP_P]);
	assert(sched_amp_choose_node(&th_ui) == &pset_nodes[PSET_AMP_P]);

	assert(sched_amp_thread_eligible_for_pset(&th_bg, pcore_set));
	assert(sched_amp_thread_eligible_for_pset(&th_util, pcore_set));
	assert(sched_amp_thread_eligible_for_pset(&th_kern, pcore_set));
	assert(sched_amp_thread_eligible_for_pset(&th_ui, pcore_set));

	assert(thread_soft_bind_pset_type(&th_bg, 'E') == KERN_INVALID_ARGUMENT);
	assert(th_bg.th_bound_pset_id == THREAD_BOUND_PSET_NONE);
	assert(thread_soft_bind_pset_type(&th_bg, 'P') == KERN_SUCCESS);
	assert(th_bg.th_bound_pset_id == pcore_set->pset_id);
	assert(thread_soft_bind_pset_id(&th_util, pcore_set->pset_id, THREAD_BIND_ELIGIBLE_ONLY) == KERN_SUCCESS);
	assert(thread_soft_bind_pset_id(&th_bg, THREAD_BOUND_PSET_NONE, THREAD_UNBIND) == KERN_SUCCESS);
	assert(thread_soft_bind_pset_id(&th_util, THREAD_BOUND_PSET_NONE, THREAD_UNBIND) == KERN_SUCCESS);

	setup_8p4e_boot();
	assert(recommended_pset_type(&th_bg) == PSET_AMP_E);
	assert(recommended_pset_type(&th_util) == PSET_AMP_E);
	assert(recommended_pset_type(&th_kern) == PSET_AMP_E);
	assert(recommended_pset_type(&th_ui) == PSET_AMP_P);
	assert(sched_amp_choose_node(&th_bg) == &pset_nodes[PSET_AMP_E]);
	assert(sched_amp_choose_node(&th_ui) == &pset_nodes[PSET_AMP_P]);
	assert(!sched_amp_thread_eligible_for_pset(&th_bg, pcore_set));
	assert(sched_amp_thread_eligible_for_pset(&th_bg, ecore_set));
	assert(sched_amp_thread_eligible_for_pset(&th_ui, pcore_set));
	assert(sched_amp_thread_eligible_for_pset(&th_ui, ecore_set));
	assert(thread_soft_bind_pset_type(&th_bg, 'E') == KERN_SUCCESS);
	assert(th_bg.th_bound_pset_id == ecore_set->pset_id);
	assert(thread_soft_bind_pset_id(&th_util, pcore_set->pset_id, THREAD_BIND_ELIGIBLE_ONLY) == KERN_INVALID_POLICY);

	printf("[PASS] test_recommended_node_eligibility_and_binding\n");
}

/* Full S2Idle / PSCI deep sleep 12 -> 1 -> 0 (PENDING_OFFLINE) -> 1..12 + RT */
static void
test_s2idle_deep_sleep_full_lifecycle_and_rt(void)
{
	struct task user_task = { .is_kernel = false };
	struct thread_group tg_e = { .recommendation = CLUSTER_TYPE_E };
	struct thread_group tg_p = { .recommendation = CLUSTER_TYPE_P };
	struct thread th_bg = { .task = &user_task, .tg = &tg_e, .base_pri = MAXPRI_THROTTLE, .sched_pri = MAXPRI_THROTTLE, .th_bound_pset_id = THREAD_BOUND_PSET_NONE };
	struct thread th_fg = { .task = &user_task, .tg = &tg_p, .base_pri = BASEPRI_FOREGROUND, .sched_pri = BASEPRI_FOREGROUND, .th_bound_pset_id = THREAD_BOUND_PSET_NONE };
	struct thread th_rt = { .task = &user_task, .tg = &tg_p, .base_pri = BASEPRI_RTQUEUES, .sched_pri = BASEPRI_RTQUEUES, .th_bound_pset_id = THREAD_BOUND_PSET_NONE };

	setup_12p_boot();

	/* Cross-cluster AMP ops must be NULL-safe no-ops */
	assert(!should_spill_to_ecores(pcore_set, &th_bg));
	assert(!sched_amp_steal_thread_enabled(pcore_set));
	assert(!sched_amp_thread_should_yield(processor_array[0], &th_bg));
	assert(sched_amp_spill_pri_probe(processor_array[0]) == -1);
	pset_lock(pcore_set);
	assert(!sched_amp_balance(processor_array[0], pcore_set));

	/* RT dispatch works cleanly with sched_num_psets == 1 */
	pset_lock(pcore_set);
	processor_t prt = sched_amp_choose_processor(pcore_set, PROCESSOR_NULL, &th_rt);
	assert(prt != PROCESSOR_NULL && prt->processor_set == pcore_set);
	pset_unlock(pcore_set);

	/* Phase 1: Progressive secondary CPU_OFF 12 -> 1 (cpu11 down to cpu1) */
	for (int c = 11; c >= 1; c--) {
		set_cpu_state(c, PROCESSOR_OFF_LINE);
		pcore_set->recommended_bitmask &= ~(1ULL << c);
		processor_array[c]->is_recommended = false;
		pcore_set->online_processor_count--;

		/* Dispatch BG, FG, RT with stale hint pointing at offline cpu c */
		thread_t ths[3] = { &th_bg, &th_fg, &th_rt };
		for (int k = 0; k < 3; k++) {
			processor_t p = thread_setrun_select_model(ths[k], processor_array[c]);
			assert(p != PROCESSOR_NULL);
			assert(p->cpu_id < c);
			assert(p->state == PROCESSOR_IDLE);
			pset_unlock(p->processor_set);
		}
	}
	assert(pcore_set->online_processor_count == 1);

	/* Phase 2: Final boot CPU deep sleep (is_final_system_sleep=true -> PENDING_OFFLINE, online=0) */
	set_cpu_state(0, PROCESSOR_PENDING_OFFLINE);
	pcore_set->online_processor_count = 0;
	assert(sched_all_cpus_offline());
	assert(!pcores_recommended(&th_bg));
	assert(!sched_amp_thread_avoid_processor(master_processor, &th_bg));

	/* Direct sched_amp_choose_processor returns NULL & unlocks pset (ZERO NULL ecore_set crash) */
	pset_lock(pcore_set);
	assert(sched_amp_choose_processor(pcore_set, PROCESSOR_NULL, &th_bg) == PROCESSOR_NULL);
	assert(!pcore_set->locked);

	/* Full thread_setrun() falls back safely to master_processor (PENDING_OFFLINE + recommended) */
	processor_t p_fb = thread_setrun_select_model(&th_bg, PROCESSOR_NULL);
	assert(p_fb == master_processor);
	pset_unlock(p_fb->processor_set);

	/* Phase 3: Wake boot CPU 0, then bring up cpu1..cpu11 through PROCESSOR_START -> PROCESSOR_IDLE */
	set_cpu_state(0, PROCESSOR_IDLE);
	pcore_set->online_processor_count = 1;
	for (int c = 1; c < 12; c++) {
		set_cpu_state(c, PROCESSOR_START);
		/* CPU in PROCESSOR_START must NEVER be picked */
		pset_lock(pcore_set);
		processor_t p = sched_amp_choose_processor(pcore_set, processor_array[c], &th_fg);
		assert(p != PROCESSOR_NULL && p->cpu_id < c);
		pset_unlock(pcore_set);

		set_cpu_state(c, PROCESSOR_IDLE);
		pcore_set->recommended_bitmask |= (1ULL << c);
		processor_array[c]->is_recommended = true;
		pcore_set->online_processor_count++;
	}
	assert(pcore_set->online_processor_count == 12);

	/* After full resume, 3-cluster symmetry is immediately active */
	int cl_cnt[3] = {0, 0, 0};
	for (int n = 0; n < 6; n++) {
		pset_lock(pcore_set);
		processor_t p = sched_amp_choose_processor(pcore_set, PROCESSOR_NULL, &th_fg);
		assert(p != PROCESSOR_NULL);
		set_cpu_state(p->cpu_id, PROCESSOR_RUNNING);
		pset_unlock(pcore_set);
		cl_cnt[p->cpu_id / 4]++;
	}
	assert(cl_cnt[0] == 2 && cl_cnt[1] == 2 && cl_cnt[2] == 2);

	printf("[PASS] test_s2idle_deep_sleep_full_lifecycle_and_rt\n");
}

/* Cluster skew bound test: strict post-dispatch skew <= 1 + 100% single-thread & balanced stickiness */
static void
test_3cluster_balancing_and_skew_bound(void)
{
	struct task user_task = { .is_kernel = false };
	struct thread_group tg_p = { .recommendation = CLUSTER_TYPE_P };
	struct thread th_fg = { .task = &user_task, .tg = &tg_p, .base_pri = BASEPRI_FOREGROUND, .sched_pri = BASEPRI_FOREGROUND, .th_bound_pset_id = THREAD_BOUND_PSET_NONE };
	struct thread th_rt = { .task = &user_task, .tg = &tg_p, .base_pri = BASEPRI_RTQUEUES, .sched_pri = BASEPRI_RTQUEUES, .th_bound_pset_id = THREAD_BOUND_PSET_NONE };

	/* 1. Progressive 1..12 concurrent threads: exact 1+1+1 / 2+2+2 / 3+3+3 / 4+4+4 */
	setup_12p_boot();
	int cluster_cnt[3] = {0, 0, 0};
	for (int n = 1; n <= 12; n++) {
		pset_lock(pcore_set);
		processor_t p = sched_amp_choose_processor(pcore_set, PROCESSOR_NULL, &th_fg);
		assert(p != PROCESSOR_NULL && p->state == PROCESSOR_IDLE);
		set_cpu_state(p->cpu_id, PROCESSOR_RUNNING);
		pset_unlock(pcore_set);
		cluster_cnt[p->cpu_id / 4]++;
		if (n % 3 == 0) {
			assert(cluster_cnt[0] == n / 3 && cluster_cnt[1] == n / 3 && cluster_cnt[2] == n / 3);
		}
	}

	/* 2. Single-thread sticky cache warmth ({0,0,0} -> 100/100 stay on cpu0) */
	setup_12p_boot();
	for (int iter = 0; iter < 100; iter++) {
		pset_lock(pcore_set);
		processor_t p = sched_amp_choose_processor(pcore_set, processor_array[0], &th_fg);
		assert(p == processor_array[0]);
		pset_unlock(pcore_set);
	}

	/* 3. Strict skew <= 1: {1,0,0} + C0 idle hint -> MUST shed to C1/C2 (post-dispatch {1,1,0}) */
	setup_12p_boot();
	set_cpu_state(1, PROCESSOR_RUNNING);
	pset_lock(pcore_set);
	processor_t p = sched_amp_choose_processor(pcore_set, processor_array[0], &th_fg);
	assert(p != PROCESSOR_NULL && p->cpu_id >= 4);
	pset_unlock(pcore_set);

	/* 4. Balanced {1,1,1} + C0 idle hint -> stays sticky on cpu0 (post-dispatch {2,1,1}, skew=1) */
	set_cpu_state(4, PROCESSOR_RUNNING);
	set_cpu_state(8, PROCESSOR_RUNNING);
	pset_lock(pcore_set);
	p = sched_amp_choose_processor(pcore_set, processor_array[0], &th_fg);
	assert(p == processor_array[0]);
	pset_unlock(pcore_set);

	/* 5. Skewed {2,1,1} + C0 idle hint -> sheds to C1/C2 (post-dispatch {2,2,1}, NEVER {3,1,1}) */
	set_cpu_state(2, PROCESSOR_RUNNING);
	pset_lock(pcore_set);
	p = sched_amp_choose_processor(pcore_set, processor_array[0], &th_fg);
	assert(p != PROCESSOR_NULL && p->cpu_id >= 4);
	pset_unlock(pcore_set);

	/* 6. Balanced {2,2,2} + C0 idle hint -> stays sticky on cpu0 */
	set_cpu_state(5, PROCESSOR_RUNNING);
	set_cpu_state(9, PROCESSOR_RUNNING);
	pset_lock(pcore_set);
	p = sched_amp_choose_processor(pcore_set, processor_array[0], &th_fg);
	assert(p == processor_array[0]);
	pset_unlock(pcore_set);

	/* 7. Skewed {3,2,2} + C0 idle hint -> sheds to C1/C2 (NEVER packs C0 to 4/4 while C1/C2 at 2/4) */
	set_cpu_state(3, PROCESSOR_RUNNING);
	pset_lock(pcore_set);
	p = sched_amp_choose_processor(pcore_set, processor_array[0], &th_fg);
	assert(p != PROCESSOR_NULL && p->cpu_id >= 4);
	pset_unlock(pcore_set);

	/* 8. RT fast-track keeps hint even when C0 is {3,2,2} */
	pset_lock(pcore_set);
	p = sched_amp_choose_processor(pcore_set, processor_array[0], &th_rt);
	assert(p == processor_array[0]);
	pset_unlock(pcore_set);

	/* 9. Balanced {3,3,3} + C0 idle hint -> stays sticky on cpu0 (post-dispatch {4,3,3}, skew=1) */
	set_cpu_state(6, PROCESSOR_RUNNING);
	set_cpu_state(10, PROCESSOR_RUNNING);
	pset_lock(pcore_set);
	p = sched_amp_choose_processor(pcore_set, processor_array[0], &th_fg);
	assert(p == processor_array[0]);
	pset_unlock(pcore_set);

	/* 10. Non-contiguous 10-core 4+3+3 Aff2 layout */
	static const uint32_t mpidrs_10p[10] = {
		0x00000, 0x00100, 0x00200, 0x00300,
		0x10000, 0x10100, 0x10200,
		0x20000, 0x20100, 0x20200,
	};
	cluster_type_t types_10p[10];
	for (int i = 0; i < 10; i++) {
		types_10p[i] = CLUSTER_TYPE_P;
	}
	setup_topology_boot(mpidrs_10p, types_10p, 10);
	assert(atomic_load(&sched_amp_allp_cluster_count) == 3);
	assert(sched_amp_allp_cluster_masks[0] == 0x00FULL);
	assert(sched_amp_allp_cluster_masks[1] == 0x070ULL);
	assert(sched_amp_allp_cluster_masks[2] == 0x380ULL);
	int x10_cnt[3] = {0, 0, 0};
	for (int n = 0; n < 9; n++) {
		pset_lock(pcore_set);
		p = sched_amp_choose_processor(pcore_set, PROCESSOR_NULL, &th_fg);
		assert(p != PROCESSOR_NULL);
		set_cpu_state(p->cpu_id, PROCESSOR_RUNNING);
		pset_unlock(pcore_set);
		x10_cnt[(p->cpu_id < 4) ? 0 : ((p->cpu_id < 7) ? 1 : 2)]++;
	}
	assert(x10_cnt[0] == 3 && x10_cnt[1] == 3 && x10_cnt[2] == 3);

	printf("[PASS] test_3cluster_balancing_and_skew_bound\n");
}

/* 20,000-step 8P+4E differential fuzz test: stock vs 0056 must be 100% identical */
static void
test_8p4e_differential_zero_regression(void)
{
	struct task user_task = { .is_kernel = false };
	struct thread_group tg_p = { .recommendation = CLUSTER_TYPE_P };
	struct thread_group tg_e = { .recommendation = CLUSTER_TYPE_E };
	struct thread th_fg = { .task = &user_task, .tg = &tg_p, .base_pri = BASEPRI_FOREGROUND, .sched_pri = BASEPRI_FOREGROUND, .th_bound_pset_id = THREAD_BOUND_PSET_NONE };
	struct thread th_bg = { .task = &user_task, .tg = &tg_e, .base_pri = MAXPRI_THROTTLE, .sched_pri = MAXPRI_THROTTLE, .th_bound_pset_id = THREAD_BOUND_PSET_NONE };
	struct thread th_rt = { .task = &user_task, .tg = &tg_p, .base_pri = BASEPRI_RTQUEUES, .sched_pri = BASEPRI_RTQUEUES, .th_bound_pset_id = THREAD_BOUND_PSET_NONE };

	setup_8p4e_boot();
	assert(!sched_amp_allp_active());

	uint64_t rng = 0x84E0BEEF12345678ULL;
	for (int step = 0; step < 20000; step++) {
		rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
		for (int c = 0; c < 12; c++) {
			bool busy = ((rng >> (c + 8)) & 1u) != 0;
			set_cpu_state(c, busy ? PROCESSOR_RUNNING : PROCESSOR_IDLE);
		}
		int which = (int)((rng >> 32) % 3u);
		thread_t th = (which == 0) ? &th_fg : ((which == 1) ? &th_bg : &th_rt);
		processor_set_t pset = (recommended_pset_type(th) == PSET_AMP_P) ? pcore_set : ecore_set;
		int hint_idx = (int)((rng >> 40) % 13u);
		processor_t hint = (hint_idx < 12) ? processor_array[hint_idx] : PROCESSOR_NULL;

		pset_lock(pset);
		processor_t p_new = choose_processor_model(pset, hint, th, true);
		if (p_new) {
			pset_unlock(pset);
		}
		pset_lock(pset);
		processor_t p_old = choose_processor_model(pset, hint, th, false);
		if (p_old) {
			pset_unlock(pset);
		}
		assert(p_new == p_old);
	}

	printf("[PASS] test_8p4e_differential_zero_regression (20000 steps 100%% identical)\n");
}

/* Concurrency regression test: 8-thread TSan concurrency + concurrent runtime re-init calls */
struct conc_worker_arg {
	int tid;
	uint64_t dispatches;
};

static _Atomic bool g_conc_stop = false;

static void *
conc_dispatch_worker(void *argp)
{
	struct conc_worker_arg *arg = (struct conc_worker_arg *)argp;
	struct task user_task = { .is_kernel = false };
	struct thread_group tg_p = { .recommendation = CLUSTER_TYPE_P };
	struct thread th = {
		.task = &user_task, .tg = &tg_p,
		.base_pri = BASEPRI_FOREGROUND, .sched_pri = BASEPRI_FOREGROUND,
		.th_bound_pset_id = THREAD_BOUND_PSET_NONE,
	};
	uint64_t rng = 0x9E3779B97F4A7C15ULL ^ (uint64_t)(arg->tid + 1) * 0xBF58476D1CE4E5B9ULL;
	processor_t last = PROCESSOR_NULL;

	for (int iter = 0; iter < 2000; iter++) {
		rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
		pset_lock(pcore_set);
		processor_t hint = ((rng >> 16) & 1u) ? last : PROCESSOR_NULL;
		processor_t p = sched_amp_choose_processor(pcore_set, hint, &th);
		assert(p != PROCESSOR_NULL);
		int cpuid = p->cpu_id;
		bool took_idle = (p->state == PROCESSOR_IDLE);
		if (took_idle) {
			set_cpu_state(cpuid, PROCESSOR_RUNNING);
		}
		pset_unlock(pcore_set);

		if (took_idle) {
			pset_lock(pcore_set);
			set_cpu_state(cpuid, PROCESSOR_IDLE);
			pset_unlock(pcore_set);
		}
		last = p;
		arg->dispatches++;
	}
	return NULL;
}

static void *
conc_reinit_worker(void *argp)
{
	(void)argp;
	while (!atomic_load_explicit(&g_conc_stop, memory_order_acquire)) {
		/* Simulates concurrent runtime ml_cpu_init_completed() / re-entry: must be 100% race-free */
		sched_amp_allp_init_phys_clusters();
	}
	return NULL;
}

static void
test_concurrent_tsan_and_reinit_race(void)
{
	setup_12p_boot();
	atomic_store_explicit(&g_conc_stop, false, memory_order_release);

	pthread_t workers[8];
	pthread_t reinit_thr;
	struct conc_worker_arg args[8];

	assert(pthread_create(&reinit_thr, NULL, conc_reinit_worker, NULL) == 0);
	for (int i = 0; i < 8; i++) {
		args[i].tid = i;
		args[i].dispatches = 0;
		assert(pthread_create(&workers[i], NULL, conc_dispatch_worker, &args[i]) == 0);
	}
	for (int i = 0; i < 8; i++) {
		assert(pthread_join(workers[i], NULL) == 0);
		assert(args[i].dispatches == 2000);
	}
	atomic_store_explicit(&g_conc_stop, true, memory_order_release);
	assert(pthread_join(reinit_thr, NULL) == 0);
	assert(atomic_load(&sched_amp_allp_cluster_count) == 3);

	printf("[PASS] test_concurrent_tsan_and_reinit_race (8 workers x 2000 + reinit, 0 races)\n");
}

static void
test_randomized_10k_workload_simulation(void)
{
	struct task user_task = { .is_kernel = false };
	struct thread_group tg_p = { .recommendation = CLUSTER_TYPE_P };
	struct thread_group tg_e = { .recommendation = CLUSTER_TYPE_E };
	struct thread threads[12];
	int running_cpu[12];

	setup_12p_boot();

	for (int i = 0; i < 12; i++) {
		threads[i].task = &user_task;
		threads[i].tg = (i < 8) ? &tg_p : &tg_e;
		threads[i].base_pri = (i < 4) ? BASEPRI_FOREGROUND : ((i < 8) ? BASEPRI_DEFAULT : BASEPRI_UTILITY);
		threads[i].sched_pri = threads[i].base_pri;
		threads[i].bound_processor = PROCESSOR_NULL;
		threads[i].last_processor = PROCESSOR_NULL;
		threads[i].th_bound_pset_id = THREAD_BOUND_PSET_NONE;
		running_cpu[i] = -1;
	}

	uint64_t rng = 0x52A11B00C12E9871ULL;
	uint64_t cluster_dispatches[3] = {0, 0, 0};

	for (int step = 0; step < 10000; step++) {
		rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
		int tid = (int)((rng >> 32) % 12u);

		if (running_cpu[tid] >= 0) {
			set_cpu_state(running_cpu[tid], PROCESSOR_IDLE);
			running_cpu[tid] = -1;
		} else {
			pset_node_t node = sched_amp_choose_node(&threads[tid]);
			assert(node == &pset_nodes[PSET_AMP_P]);
			processor_set_t start_pset = node->psets;
			pset_lock(start_pset);
			processor_t hint = ((rng >> 16) & 3u) == 0 ? PROCESSOR_NULL : threads[tid].last_processor;
			processor_t p = sched_amp_choose_processor(start_pset, hint, &threads[tid]);
			assert(p != PROCESSOR_NULL && p->state == PROCESSOR_IDLE);
			set_cpu_state(p->cpu_id, PROCESSOR_RUNNING);
			pset_unlock(p->processor_set);
			threads[tid].last_processor = p;
			running_cpu[tid] = p->cpu_id;
			cluster_dispatches[p->cpu_id / 4]++;
		}
	}

	uint64_t total = cluster_dispatches[0] + cluster_dispatches[1] + cluster_dispatches[2];
	assert(total > 4000);
	for (int c = 0; c < 3; c++) {
		double share = (double)cluster_dispatches[c] * 100.0 / (double)total;
		assert(share >= 28.0 && share <= 39.0);
	}
	printf("[PASS] test_randomized_10k_workload_simulation (C0=%llu C1=%llu C2=%llu)\n",
	    (unsigned long long)cluster_dispatches[0],
	    (unsigned long long)cluster_dispatches[1],
	    (unsigned long long)cluster_dispatches[2]);
}

static void
test_patch_contract_invariants(void)
{
	const char *path = "patches/xnu-x1e/0056-x1e-sched-amp-allp-topology.patch";
	FILE *fp = fopen(path, "rb");
	if (!fp) {
		printf("[SKIP] test_patch_contract_invariants (not run from repo root)\n");
		return;
	}
	assert(fseek(fp, 0, SEEK_END) == 0);
	long sz = ftell(fp);
	assert(sz > 0 && sz < 1024 * 1024);
	rewind(fp);
	char *buf = (char *)malloc((size_t)sz + 1);
	assert(buf != NULL);
	assert(fread(buf, 1, (size_t)sz, fp) == (size_t)sz);
	buf[sz] = '\0';
	fclose(fp);

	/* Security contract: zero writable CTLFLAG_ANYBODY or new sysctls */
	assert(strstr(buf, "CTLFLAG_ANYBODY") == NULL);
	assert(strstr(buf, "SYSCTL_") == NULL);

	/* Required core symbols & patch contract invariants */
	assert(strstr(buf, "sched_amp_allp_active") != NULL);
	assert(strstr(buf, "sched_amp_allp_init_phys_clusters") != NULL);
	assert(strstr(buf, "sched_amp_allp_clusters_inited") != NULL);
	assert(strstr(buf, "sched_amp_allp_cluster_overloaded") != NULL);
	assert(strstr(buf, "sched_amp_allp_choose_idle_cpu") != NULL);
	assert(strstr(buf, "other_active + 1 <= hint_active") != NULL);
	assert(strstr(buf, "eff_ecount") != NULL);
	assert(strstr(buf, "assert(pset_array[1] == NULL)") != NULL);
	assert(strstr(buf, "topo->cluster_types == BIT(CLUSTER_TYPE_P)") != NULL);

	/* File boundary: touches only the 6 XNU scheduler/topology files */
	assert(strstr(buf, "diff --git a/osfmk/arm/machine_routines_common.c b/osfmk/arm/machine_routines_common.c") != NULL);
	assert(strstr(buf, "diff --git a/osfmk/kern/processor.c b/osfmk/kern/processor.c") != NULL);
	assert(strstr(buf, "diff --git a/osfmk/kern/sched_amp.c b/osfmk/kern/sched_amp.c") != NULL);
	assert(strstr(buf, "diff --git a/osfmk/kern/sched_amp_common.c b/osfmk/kern/sched_amp_common.c") != NULL);
	assert(strstr(buf, "diff --git a/osfmk/kern/sched_amp_common.h b/osfmk/kern/sched_amp_common.h") != NULL);
	assert(strstr(buf, "diff --git a/osfmk/kern/sched_prim.c b/osfmk/kern/sched_prim.c") != NULL);

	free(buf);
	printf("[PASS] test_patch_contract_invariants\n");
}

int
main(void)
{
	test_boot_without_cpu_init_completed();
	test_boot_init_and_assertions();
	test_l2_cache_sharing_and_perflevels();
	test_qos_max_parallelism_all_policies();
	test_recommended_node_eligibility_and_binding();
	test_s2idle_deep_sleep_full_lifecycle_and_rt();
	test_3cluster_balancing_and_skew_bound();
	test_8p4e_differential_zero_regression();
	test_concurrent_tsan_and_reinit_race();
	test_randomized_10k_workload_simulation();
	test_patch_contract_invariants();
	reset_state();
	printf("test_sched_amp_allp: ALL PASSED\n");
	return 0;
}
