// SPDX-License-Identifier: GPL-2.0-only

#include <linux/ktime.h>
#include <linux/sched/clock.h>
#include <linux/sort.h>
#include <linux/random.h>
#include "nvmev.h"
#include "conv_ftl.h"

#define INVALID_VAL 67108864
#define SCALE 1000

static int segment_total_cnt = 0;
static uint64_t write_cnt = 0;
static uint64_t spo_cnt = 0;
static void spo_dummy_write(struct conv_ftl *conv_ftl);
static uint64_t get_ppn(learned_mgmt *lm, uint64_t lpn, simple_segment *lru_en);
static uint64_t translation_page_read(struct conv_ftl *conv_ftl, struct nvmev_request *req, struct ppa *ppa);
static void mark_page_valid(struct conv_ftl *conv_ftl, struct ppa *ppa);
static void mark_page_invalid(struct conv_ftl *conv_ftl, struct ppa *ppa);
static bool valid_ppa(struct conv_ftl *conv_ftl, struct ppa *ppa);
static bool mapped_ppa(struct ppa *ppa);
static learned_mgmt *learned_segments_init(struct conv_ftl *conv_ftl);
static int segment_search_simple_segment(simple_segment *sg, uint64_t lpn, uint64_t *ppn, learned_mgmt *lm, simple_segment *lru_en);
uint64_t translation_page_read_no_req(struct conv_ftl *conv_ftl, struct ppa *ppa);

static void LeastSquare(uint64_t *x, uint64_t *y, int num, int64_t *w_inter, int64_t *w_decimal, int64_t *b);
static void quick_sort(uint64_t *a, int low, int high);
static void count_segments(struct conv_ftl *conv_ftl);

static uint64_t cmt_hash(uint64_t lpn)
{
	return lpn % CMT_HASH_SIZE;
}

static struct cmt_entry *find_hash_entry(hash_table *ht, uint64_t lpn)
{
	uint64_t pos = cmt_hash(lpn);
	cmt_entry *entry = ht->cmt_table[pos];
	while (entry != NULL && entry->lpn != lpn) {
		entry = entry->next;
	}
	return entry;
}

static void insert_cmt_hashtable(hash_table *ht, cmt_entry *entry)
{
	uint64_t pos = cmt_hash(entry->lpn);
	entry->next = ht->cmt_table[pos];
	ht->cmt_table[pos] = entry;
}

static bool delete_cmt_hashnode(hash_table *ht, cmt_entry *entry)
{
	uint64_t pos = cmt_hash(entry->lpn);
	cmt_entry *tmp_entry = ht->cmt_table[pos], *pre_entry;
	if (tmp_entry == entry) {
		ht->cmt_table[pos] = tmp_entry->next;
		tmp_entry->next = NULL;
	} else {
		pre_entry = tmp_entry;
		tmp_entry = tmp_entry->next;
		while (tmp_entry != NULL && tmp_entry != entry) {
			pre_entry = tmp_entry;
			tmp_entry = tmp_entry->next;
		}
		if (tmp_entry == NULL)
		{
			return false;
		}
		pre_entry->next = tmp_entry->next;
		tmp_entry->next = NULL;
	}
	return true;
}

static void init_gtd(struct conv_ftl *conv_ftl)
{
	struct ssd *ssd = conv_ftl->ssd;
	struct ssdparams *spp = &ssd->sp;
	int i;
	conv_ftl->gtd = vmalloc(sizeof(struct ppa) * spp->tt_gtd_size);
	for (i = 0; i < spp->tt_gtd_size; i++) {
		conv_ftl->gtd[i].ppa = UNMAPPED_PPA;
	}
}

static struct ppa get_gtd_ent(struct conv_ftl *conv_ftl, uint64_t tvpn)
{
	return conv_ftl->gtd[tvpn];
}

static void set_gtd_ent(struct conv_ftl *conv_ftl, uint64_t tvpn, struct ppa *ppa)
{
	NVMEV_ASSERT(tvpn < conv_ftl->ssd->sp.tt_gtd_size);
	conv_ftl->gtd[tvpn] = *ppa;
}

static void init_cmt(struct conv_ftl *conv_ftl)
{
	struct ssdparams *spp = &conv_ftl->ssd->sp;
	struct cmt_mgmt *cm = &conv_ftl->cm;
	struct cmt_entry *cmt_entry;
	struct hash_table *ht = &cm->ht;
	int i;

	cm->tt_entries = spp->tt_cmt_size;
	cm->free_cmt_entry_cnt = 0;
	cm->used_cmt_entry_cnt = 0;
	cm->cmt_entries = vmalloc(sizeof(struct cmt_entry) * cm->tt_entries);
	INIT_LIST_HEAD(&cm->free_cmt_entry_list);
	INIT_LIST_HEAD(&cm->cmt_entry_list);

	for (i = 0; i < spp->tt_cmt_size; i++) {
		cmt_entry = &cm->cmt_entries[i];
		cmt_entry->dirty = CLEAN;
		cmt_entry->lpn = INVALID_LPN;
		cmt_entry->next = NULL;

		list_add_tail(&cmt_entry->entry, &cm->free_cmt_entry_list);
		cm->free_cmt_entry_cnt++;
	}
	NVMEV_ASSERT(cm->free_cmt_entry_cnt == cm->tt_entries);

	for (i = 0; i < CMT_HASH_SIZE; i++) {
		ht->cmt_table[i] = NULL;
	}
}

static bool last_pg_in_wordline(struct conv_ftl *conv_ftl, struct ppa *ppa)
{
	struct ssdparams *spp = &conv_ftl->ssd->sp;
	return (ppa->g.pg % spp->pgs_per_oneshotpg) == (spp->pgs_per_oneshotpg - 1);
}

static bool should_gc(struct conv_ftl *conv_ftl)
{
	return (conv_ftl->lm.free_line_cnt <= conv_ftl->cp.gc_thres_lines);
}

static bool should_gc_high(struct conv_ftl *conv_ftl)
{
	return conv_ftl->lm.free_line_cnt <= conv_ftl->cp.gc_thres_lines_high;
}

static struct ppa get_maptbl_ent(struct conv_ftl *conv_ftl, uint64_t lpn)
{
	return conv_ftl->maptbl[lpn];
}

static void set_maptbl_ent(struct conv_ftl *conv_ftl, uint64_t lpn, struct ppa *ppa)
{
	NVMEV_ASSERT(lpn < conv_ftl->ssd->sp.tt_pgs);
	conv_ftl->maptbl[lpn] = *ppa;
}

static uint64_t ppa2pgidx(struct conv_ftl *conv_ftl, struct ppa *ppa)
{
	struct ssdparams *spp = &conv_ftl->ssd->sp;
	uint64_t pgidx;

	NVMEV_DEBUG_VERBOSE("%s: ch:%d, lun:%d, pl:%d, blk:%d, pg:%d\n", __func__,
			ppa->g.ch, ppa->g.lun, ppa->g.pl, ppa->g.blk, ppa->g.pg);

	pgidx = ppa->g.ch * spp->pgs_per_ch + ppa->g.lun * spp->pgs_per_lun +
		ppa->g.pl * spp->pgs_per_pl + ppa->g.blk * spp->pgs_per_blk + ppa->g.pg;

	NVMEV_ASSERT(pgidx < spp->tt_pgs);

	return pgidx;
}

static uint64_t get_rmap_ent(struct conv_ftl *conv_ftl, struct ppa *ppa)
{
	uint64_t pgidx = ppa2pgidx(conv_ftl, ppa);

	return conv_ftl->rmap[pgidx];
}

/* set rmap[page_no(ppa)] -> lpn */
static void set_rmap_ent(struct conv_ftl *conv_ftl, uint64_t lpn, struct ppa *ppa)
{
	uint64_t pgidx = ppa2pgidx(conv_ftl, ppa);

	conv_ftl->rmap[pgidx] = lpn;
}

static int victim_line_cmp_pri(pqueue_pri_t next, pqueue_pri_t curr)
{
	return (next > curr);
}

static pqueue_pri_t victim_line_get_pri(void *a)
{
	return ((struct line *)a)->vpc;
}

static void victim_line_set_pri(void *a, pqueue_pri_t pri)
{
	((struct line *)a)->vpc = pri;
}

static size_t victim_line_get_pos(void *a)
{
	return ((struct line *)a)->pos;
}

static void victim_line_set_pos(void *a, size_t pos)
{
	((struct line *)a)->pos = pos;
}

static void consume_write_credit(struct conv_ftl *conv_ftl)
{
	conv_ftl->wfc.write_credits--;
}

static void foreground_gc(struct conv_ftl *conv_ftl);

static void check_and_refill_write_credit(struct conv_ftl *conv_ftl)
{
	struct write_flow_control *wfc = &(conv_ftl->wfc);
	if (wfc->write_credits <= 0) {
		foreground_gc(conv_ftl);

		wfc->write_credits += wfc->credits_to_refill;
	}
}

static void init_lines(struct conv_ftl *conv_ftl)
{
	struct ssdparams *spp = &conv_ftl->ssd->sp;
	struct line_mgmt *lm = &conv_ftl->lm;
	struct line *line;
	int i;

	lm->tt_lines = spp->blks_per_pl;
	NVMEV_ASSERT(lm->tt_lines == spp->tt_lines);
	lm->lines = vmalloc(sizeof(struct line) * lm->tt_lines);

	INIT_LIST_HEAD(&lm->free_line_list);
	INIT_LIST_HEAD(&lm->full_line_list);

	lm->victim_line_pq = pqueue_init(spp->tt_lines, victim_line_cmp_pri, victim_line_get_pri,
					 victim_line_set_pri, victim_line_get_pos,
					 victim_line_set_pos);

	lm->free_line_cnt = 0;
	for (i = 0; i < lm->tt_lines; i++) {
		lm->lines[i] = (struct line){
			.id = i,
			.ipc = 0,
			.vpc = 0,
			.pos = 0,
			.entry = LIST_HEAD_INIT(lm->lines[i].entry),
		};

		/* initialize all the lines as free lines */
		list_add_tail(&lm->lines[i].entry, &lm->free_line_list);
		lm->free_line_cnt++;
	}

	NVMEV_ASSERT(lm->free_line_cnt == lm->tt_lines);
	lm->victim_line_cnt = 0;
	lm->full_line_cnt = 0;
}

static void remove_lines(struct conv_ftl *conv_ftl)
{
	pqueue_free(conv_ftl->lm.victim_line_pq);
	vfree(conv_ftl->lm.lines);
}

static void init_write_flow_control(struct conv_ftl *conv_ftl)
{
	struct write_flow_control *wfc = &(conv_ftl->wfc);
	struct ssdparams *spp = &conv_ftl->ssd->sp;

	wfc->write_credits = spp->pgs_per_line;
	wfc->credits_to_refill = spp->pgs_per_line;
}

static void check_addr(int a, int max)
{
	NVMEV_ASSERT(a >= 0 && a < max);
}

static struct line *get_next_free_line(struct conv_ftl *conv_ftl)
{
	struct line_mgmt *lm = &conv_ftl->lm;
	struct line *curline = list_first_entry_or_null(&lm->free_line_list, struct line, entry);

	if (!curline) {
		NVMEV_ERROR("No free line left in VIRT !!!!\n");
		return NULL;
	}

	list_del_init(&curline->entry);
	lm->free_line_cnt--;
	NVMEV_DEBUG("%s: free_line_cnt %d\n", __func__, lm->free_line_cnt);
	return curline;
}

static struct write_pointer *__get_wp(struct conv_ftl *ftl, uint32_t io_type)
{
	if (io_type == USER_IO) {
		return &ftl->wp;
	} else if (io_type == GC_IO) {
		return &ftl->gc_wp;
	}

	NVMEV_ASSERT(0);
	return NULL;
}

static struct trans_write_pointer *__get_twp(struct conv_ftl *ftl, uint32_t io_type)
{
	if (io_type == USER_IO) {
		return &ftl->twp;
	} else if (io_type == GC_IO) {
		return &ftl->gc_twp;
	}

	NVMEV_ASSERT(0);
	return NULL;
}

static void prepare_write_pointer(struct conv_ftl *conv_ftl, uint32_t io_type)
{
	struct write_pointer *wp = __get_wp(conv_ftl, io_type);
	struct line *curline = get_next_free_line(conv_ftl);

	NVMEV_ASSERT(wp);
	NVMEV_ASSERT(curline);

	/* wp->curline is always our next-to-write super-block */
	*wp = (struct write_pointer){
		.curline = curline,
		.ch = 0,
		.lun = 0,
		.pg = 0,
		.blk = curline->id,
		.pl = 0,
	};
	wp->curline->type = DATA;
}

static void prepare_trans_write_pointer(struct conv_ftl *conv_ftl, uint32_t io_type)
{
	struct trans_write_pointer *twp = __get_twp(conv_ftl, io_type);
	struct line *curline = get_next_free_line(conv_ftl);

	NVMEV_ASSERT(twp);
	NVMEV_ASSERT(curline);

	*twp = (struct trans_write_pointer) {
		.curline = curline,
		.ch = 0,
		.lun = 0,
		.pg = 0,
		.blk = curline->id,
		.pl = 0,
	};
	twp->curline->type = TRANS;
}

static void advance_write_pointer(struct conv_ftl *conv_ftl, uint32_t io_type)
{
	struct ssdparams *spp = &conv_ftl->ssd->sp;
	struct line_mgmt *lm = &conv_ftl->lm;
	struct write_pointer *wpp = __get_wp(conv_ftl, io_type);

	check_addr(wpp->ch, spp->nchs);
	wpp->ch++;
	if (wpp->ch == spp->nchs) {
		wpp->ch = 0;
		check_addr(wpp->lun, spp->luns_per_ch);
		wpp->lun++;

		if (wpp->lun == spp->luns_per_ch) {
			wpp->lun = 0;
			check_addr(wpp->pg, spp->pgs_per_blk);
			wpp->pg++;
			if (wpp->pg == spp->pgs_per_blk) {
				wpp->pg = 0;

				if (wpp->curline->vpc == spp->pgs_per_line) {
					/* all pgs are still valid, move to full line list */
					NVMEV_ASSERT(wpp->curline->ipc == 0);
					list_add_tail(&wpp->curline->entry, &lm->full_line_list);
					lm->full_line_cnt++;
					NVMEV_DEBUG_VERBOSE("wpp: move line to full_line_list\n");
				} else {
					NVMEV_DEBUG_VERBOSE("wpp: line is moved to victim list\n");
					NVMEV_ASSERT(wpp->curline->vpc >= 0 && wpp->curline->vpc < spp->pgs_per_line);
					/* there must be some invalid pages in this line */
					NVMEV_ASSERT(wpp->curline->ipc > 0);
					pqueue_insert(lm->victim_line_pq, wpp->curline);
					lm->victim_line_cnt++;
				}
				
				wpp->curline = NULL;
				check_addr(wpp->blk, spp->blks_per_pl);
				wpp->curline = get_next_free_line(conv_ftl);

				wpp->curline->type = DATA;
				wpp->blk = wpp->curline->id;
				check_addr(wpp->blk, spp->blks_per_pl);

				/* make sure we are starting from page 0 in the super block */
				NVMEV_ASSERT(wpp->pg == 0);
				NVMEV_ASSERT(wpp->lun == 0);
				NVMEV_ASSERT(wpp->ch == 0);
				/* TODO: assume # of pl_per_lun is 1, fix later */
				NVMEV_ASSERT(wpp->pl == 0);
			}
		}
	}
}

static void advance_trans_write_pointer(struct conv_ftl *conv_ftl, uint32_t io_type)
{
	struct ssdparams *spp = &conv_ftl->ssd->sp;
	struct line_mgmt *lm = &conv_ftl->lm;
	struct trans_write_pointer *wpp = __get_twp(conv_ftl, io_type);

	check_addr(wpp->ch, spp->nchs);
	wpp->ch++;
	if (wpp->ch == spp->nchs) {
		wpp->ch = 0;
		check_addr(wpp->lun, spp->luns_per_ch);
		wpp->lun++;

		if (wpp->lun == spp->luns_per_ch) {
			wpp->lun = 0;
			check_addr(wpp->pg, spp->pgs_per_blk);
			wpp->pg++;
			if (wpp->pg == spp->pgs_per_blk) {
				wpp->pg = 0;

				if (wpp->curline->vpc == spp->pgs_per_line) {
					/* all pgs are still valid, move to full line list */
					NVMEV_ASSERT(wpp->curline->ipc == 0);
					list_add_tail(&wpp->curline->entry, &lm->full_line_list);
					lm->full_line_cnt++;
					NVMEV_DEBUG_VERBOSE("wpp: move line to full_line_list\n");
				} else {
					NVMEV_DEBUG_VERBOSE("wpp: line is moved to victim list\n");
					NVMEV_ASSERT(wpp->curline->vpc >= 0 && wpp->curline->vpc < spp->pgs_per_line);
					/* there must be some invalid pages in this line */
					NVMEV_ASSERT(wpp->curline->ipc > 0);
					pqueue_insert(lm->victim_line_pq, wpp->curline);
					lm->victim_line_cnt++;
				}
				
				wpp->curline = NULL;
				check_addr(wpp->blk, spp->blks_per_pl);
				wpp->curline = get_next_free_line(conv_ftl);

				wpp->curline->type = TRANS;
				wpp->blk = wpp->curline->id;
				check_addr(wpp->blk, spp->blks_per_pl);

				/* make sure we are starting from page 0 in the super block */
				NVMEV_ASSERT(wpp->pg == 0);
				NVMEV_ASSERT(wpp->lun == 0);
				NVMEV_ASSERT(wpp->ch == 0);
				/* TODO: assume # of pl_per_lun is 1, fix later */
				NVMEV_ASSERT(wpp->pl == 0);
			}
		}
	}
}

static struct ppa get_new_page(struct conv_ftl *conv_ftl, uint32_t io_type)
{
	struct ppa ppa;
	struct write_pointer *wp = __get_wp(conv_ftl, io_type);

	ppa.ppa = 0;
	ppa.g.ch = wp->ch;
	ppa.g.lun = wp->lun;
	ppa.g.pg = wp->pg;
	ppa.g.blk = wp->blk;
	ppa.g.pl = wp->pl;

	NVMEV_ASSERT(ppa.g.pl == 0);

	return ppa;
}

static struct ppa get_new_trans_page(struct conv_ftl *conv_ftl, uint32_t io_type)
{
	struct ppa ppa;
	struct trans_write_pointer *twp = __get_twp(conv_ftl, io_type);

	ppa.ppa = 0;
	ppa.g.ch = twp->ch;
	ppa.g.lun = twp->lun;
	ppa.g.pg = twp->pg;
	ppa.g.blk = twp->blk;
	ppa.g.pl = twp->pl;

	NVMEV_ASSERT(ppa.g.pl == 0);

	return ppa;
}

static void init_maptbl(struct conv_ftl *conv_ftl)
{
	int i;
	struct ssdparams *spp = &conv_ftl->ssd->sp;

	conv_ftl->maptbl = vmalloc(sizeof(struct ppa) * spp->tt_pgs);
	for (i = 0; i < spp->tt_pgs; i++) {
		conv_ftl->maptbl[i].ppa = UNMAPPED_PPA;
	}
}

static void remove_maptbl(struct conv_ftl *conv_ftl)
{
	vfree(conv_ftl->maptbl);
}

static void init_rmap(struct conv_ftl *conv_ftl)
{
	int i;
	struct ssdparams *spp = &conv_ftl->ssd->sp;

	conv_ftl->rmap = vmalloc(sizeof(uint64_t) * spp->tt_pgs);
	for (i = 0; i < spp->tt_pgs; i++) {
		conv_ftl->rmap[i] = INVALID_LPN;
	}
}

static void remove_rmap(struct conv_ftl *conv_ftl)
{
	vfree(conv_ftl->rmap);
}

static uint64_t translation_page_write_via_tvpn(struct conv_ftl *conv_ftl, struct ppa *old_ppa, uint64_t tvpn)
{
	struct ssd *ssd = conv_ftl->ssd;
	struct ppa new_ppa;
	struct nand_cmd twr;
	uint64_t lat = 0;

	if (mapped_ppa(old_ppa)) {
		mark_page_invalid(conv_ftl, old_ppa);
		set_rmap_ent(conv_ftl, INVALID_LPN, old_ppa);
	}
	new_ppa = get_new_trans_page(conv_ftl, USER_IO);

	set_gtd_ent(conv_ftl, tvpn, &new_ppa);
	set_rmap_ent(conv_ftl, tvpn, &new_ppa);
	mark_page_valid(conv_ftl, &new_ppa);

	advance_trans_write_pointer(conv_ftl, USER_IO);

	twr.type = USER_IO;
	twr.cmd = NAND_WRITE;
	twr.stime = 0;
	twr.ppa = &new_ppa;
	lat = ssd_advance_nand(ssd, &twr);

	return lat;

}

static uint64_t translation_page_new_write(struct conv_ftl *conv_ftl, uint64_t tvpn)
{
	struct ssd *ssd = conv_ftl->ssd;
	struct ppa new_ppa;
	struct nand_cmd twr;
	uint64_t lat = 0;
	new_ppa = get_new_trans_page(conv_ftl, USER_IO);
	set_gtd_ent(conv_ftl, tvpn, &new_ppa);
	set_rmap_ent(conv_ftl, tvpn, &new_ppa);
	mark_page_valid(conv_ftl, &new_ppa);
	advance_trans_write_pointer(conv_ftl, USER_IO);
	
	twr.type = USER_IO;
	twr.cmd = NAND_WRITE;
	twr.stime = 0;
	twr.ppa = &new_ppa;
	lat = ssd_advance_nand(ssd, &twr);
	
	return lat;
}

static void insert_segment_to_cmt(struct conv_ftl *conv_ftl, uint64_t lpn, simple_segment sm)
{
	struct cmt_mgmt *cm = &conv_ftl->cm;
	struct hash_table *ht = &cm->ht;
	struct cmt_entry *cmt_entry;

	cmt_entry = list_first_entry_or_null(&cm->free_cmt_entry_list, struct cmt_entry, entry);
	list_del_init(&cmt_entry->entry);
	cm->free_cmt_entry_cnt--;
	cmt_entry->sm.inter = sm.inter;
	cmt_entry->sm.k_inter = sm.k_inter;
	cmt_entry->sm.k_decimal = sm.k_decimal;
	cmt_entry->sm.slpa = sm.slpa;
	cmt_entry->sm.len = sm.len;
	cmt_entry->sm.is_accurate = sm.is_accurate;
	cmt_entry->dirty = CLEAN;
	cmt_entry->next = NULL;
	cmt_entry->lpn = lpn;
#if 1
	//LEAST_ENABLE
	cmt_entry->sm.offset_info_cnt = sm.offset_info_cnt;
	memcpy(cmt_entry->sm.offset_info, sm.offset_info, sizeof(struct offset_info) * MAX_OFFSET_INFO_CNT);
#endif
	list_add(&cmt_entry->entry, &cm->cmt_entry_list);
	cm->used_cmt_entry_cnt++;
	insert_cmt_hashtable(ht, cmt_entry);
}

static void evict_entry_from_cmt(struct conv_ftl *conv_ftl)
{
	struct cmt_mgmt *cm = &conv_ftl->cm;
	struct cmt_entry *cmt_entry;
	struct hash_table *ht = &cm->ht;

	cmt_entry = list_last_entry(&cm->cmt_entry_list, struct cmt_entry, entry);
	list_del_init(&cmt_entry->entry);

	if (!delete_cmt_hashnode(ht, cmt_entry)) {
		NVMEV_ERROR("error, removed entry is not in hash table!\n");
	}

	cmt_entry->dirty = CLEAN;
	cmt_entry->lpn = INVALID_LPN;
	list_add_tail(&cmt_entry->entry, &cm->free_cmt_entry_list);
	cm->free_cmt_entry_cnt++;
	cm->used_cmt_entry_cnt--;
}

static struct nand_lun *process_translation_page_read(struct conv_ftl *conv_ftl, struct nvmev_request *req, uint64_t lpn, uint64_t *ppn)
{
	struct ssd *ssd = conv_ftl->ssd;
	struct ssdparams *spp = &ssd->sp;
	struct ppa ppa;
	uint64_t tvpn;
	struct nand_lun *lunp;
	struct cmt_mgmt *cm = &conv_ftl->cm;
	simple_segment sm;
	sm.len = -1;

	tvpn = lpn / spp->ents_per_pg;
	ppa = get_gtd_ent(conv_ftl, tvpn);
	if (!mapped_ppa(&ppa) || !valid_ppa(conv_ftl, &ppa)) {
		return NULL;
	}
	translation_page_read(conv_ftl, req, &ppa);
	lunp = get_lun(ssd, &ppa);

	*ppn = get_ppn(conv_ftl->lem, lpn, &sm);
	if (sm.len >= 0) {
		if (cm->used_cmt_entry_cnt < cm->tt_entries) {
			insert_segment_to_cmt(conv_ftl, tvpn, sm);
		} else if (cm->used_cmt_entry_cnt == cm->tt_entries) {
			evict_entry_from_cmt(conv_ftl);
			insert_segment_to_cmt(conv_ftl, tvpn, sm);
		} else {
			NVMEV_ERROR("wrong! cmt used entries exeed total entries!\n");
			NVMEV_ERROR("%d %d sm.len %d\n", cm->used_cmt_entry_cnt, cm->tt_entries, sm.len);
		}
	}

	return lunp;
}

static uint64_t translation_page_read(struct conv_ftl *conv_ftl, struct nvmev_request *req, struct ppa *ppa)
{
	struct ssd *ssd = conv_ftl->ssd;
	uint64_t lat = 0;
	struct nand_cmd trd;
	trd.type = USER_IO;
	trd.cmd = NAND_READ;
	trd.stime = req->nsecs_start;
	trd.ppa = ppa;
	lat = ssd_advance_nand(ssd, &trd);
	return lat;

}

uint64_t translation_page_read_no_req(struct conv_ftl *conv_ftl, struct ppa *ppa)
{
	struct ssd *ssd = conv_ftl->ssd;
	uint64_t lat = 0;
	struct nand_cmd trd;
	trd.type = USER_IO;
	trd.cmd = NAND_READ;
	trd.stime = 0;
	trd.ppa = ppa;
	lat = ssd_advance_nand(ssd, &trd);

	return lat;
}

static void conv_init_ftl(struct conv_ftl *conv_ftl, struct convparams *cpp, struct ssd *ssd)
{
	/*copy convparams*/
	conv_ftl->cp = *cpp;

	conv_ftl->ssd = ssd;

	/* initialize maptbl */
	init_maptbl(conv_ftl); // mapping table

	/* initialize rmap */
	init_rmap(conv_ftl); // reverse mapping table (?)

	/* initialize all the lines */
	init_lines(conv_ftl);

	init_gtd(conv_ftl);
	init_cmt(conv_ftl);

	conv_ftl->lem = learned_segments_init(conv_ftl);
	/* initialize write pointer, this is how we allocate new pages for writes */
	prepare_write_pointer(conv_ftl, USER_IO);
	prepare_write_pointer(conv_ftl, GC_IO);

	prepare_trans_write_pointer(conv_ftl, USER_IO);
	prepare_trans_write_pointer(conv_ftl, GC_IO);

	init_write_flow_control(conv_ftl);

	NVMEV_INFO("Init FTL instance with %d channels (%ld pages)\n", conv_ftl->ssd->sp.nchs,
		   conv_ftl->ssd->sp.tt_pgs);

	return;
}

static void conv_remove_ftl(struct conv_ftl *conv_ftl)
{
	remove_lines(conv_ftl);
	remove_rmap(conv_ftl);
	remove_maptbl(conv_ftl);
}

static void conv_init_params(struct convparams *cpp)
{
	cpp->op_area_pcent = OP_AREA_PERCENT;
	cpp->gc_thres_lines = 2; /* Need only two lines.(host write, gc)*/
	cpp->gc_thres_lines_high = 2; /* Need only two lines.(host write, gc)*/
	cpp->enable_gc_delay = 1;
	cpp->single_read = 0;
	cpp->double_read = 0;
	cpp->triple_read = 0;
	cpp->model_try = 0;
	cpp->model_hit = 0;
	cpp->pba_pcent = (int)((1 + cpp->op_area_pcent) * 100);
}

void conv_init_namespace(struct nvmev_ns *ns, uint32_t id, uint64_t size, void *mapped_addr,
			 uint32_t cpu_nr_dispatcher)
{
	struct ssdparams spp;
	struct convparams cpp;
	struct conv_ftl *conv_ftls;
	struct ssd *ssd;
	uint32_t i;
	const uint32_t nr_parts = SSD_PARTITIONS;

	ssd_init_params(&spp, size, nr_parts);
	conv_init_params(&cpp);

	conv_ftls = kmalloc(sizeof(struct conv_ftl) * nr_parts, GFP_KERNEL);

	for (i = 0; i < nr_parts; i++) {
		ssd = kmalloc(sizeof(struct ssd), GFP_KERNEL);
		ssd_init(ssd, &spp, cpu_nr_dispatcher);
		conv_init_ftl(&conv_ftls[i], &cpp, ssd);
	}

	ssd->buffer_lpns = vmalloc(sizeof(uint64_t) * ssd->sp.buffer_size); 
	/* PCIe, Write buffer are shared by all instances*/
	for (i = 1; i < nr_parts; i++) {
		kfree(conv_ftls[i].ssd->pcie->perf_model);
		kfree(conv_ftls[i].ssd->pcie);
		kfree(conv_ftls[i].ssd->write_buffer);

		conv_ftls[i].ssd->pcie = conv_ftls[0].ssd->pcie;
		conv_ftls[i].ssd->write_buffer = conv_ftls[0].ssd->write_buffer;
	}

	ns->id = id;
	ns->csi = NVME_CSI_NVM;
	ns->nr_parts = nr_parts;
	ns->ftls = (void *)conv_ftls;
	ns->size = (uint64_t)((size * 100) / cpp.pba_pcent);
	ns->mapped = mapped_addr;
	/*register io command handler*/
	ns->proc_io_cmd = conv_proc_nvme_io_cmd;

	NVMEV_INFO("FTL physical space: %lld, logical space: %lld (physical/logical * 100 = %d)\n",
		   size, ns->size, cpp.pba_pcent);

	return;
}

void conv_remove_namespace(struct nvmev_ns *ns)
{
	struct conv_ftl *conv_ftls = (struct conv_ftl *)ns->ftls;
	const uint32_t nr_parts = SSD_PARTITIONS;
	uint32_t i;

	/* PCIe, Write buffer are shared by all instances*/
	for (i = 1; i < nr_parts; i++) {
		/*
		 * These were freed from conv_init_namespace() already.
		 * Mark these NULL so that ssd_remove() skips it.
		 */
		conv_ftls[i].ssd->pcie = NULL;
		conv_ftls[i].ssd->write_buffer = NULL;
	}

	for (i = 0; i < nr_parts; i++) {
		conv_remove_ftl(&conv_ftls[i]);
		ssd_remove(conv_ftls[i].ssd);
		kfree(conv_ftls[i].ssd);
	}

	kfree(conv_ftls);
	ns->ftls = NULL;
}

static bool valid_ppa(struct conv_ftl *conv_ftl, struct ppa *ppa)
{
	struct ssdparams *spp = &conv_ftl->ssd->sp;
	int ch = ppa->g.ch;
	int lun = ppa->g.lun;
	int pl = ppa->g.pl;
	int blk = ppa->g.blk;
	int pg = ppa->g.pg;
	int sec = ppa->g.sec;

	if (ch < 0 || ch >= spp->nchs)
		return false;
	if (lun < 0 || lun >= spp->luns_per_ch)
		return false;
	if (pl < 0 || pl >= spp->pls_per_lun)
		return false;
	if (blk < 0 || blk >= spp->blks_per_pl)
		return false;
	if (pg < 0 || pg >= spp->pgs_per_blk)
		return false;
	if (sec < 0 || sec >= spp->secs_per_pg)
		return false;

	return true;
}

static bool valid_lpn(struct conv_ftl *conv_ftl, uint64_t lpn)
{
	return (lpn < conv_ftl->ssd->sp.tt_pgs);
}

static bool mapped_ppa(struct ppa *ppa)
{
	return !(ppa->ppa == UNMAPPED_PPA);
}

static uint64_t get_upper_lpn_bound(simple_segment *sg) {
	uint64_t ub = sg->slpa + sg->len;
	return ub;
}

static uint64_t get_lower_lpn_bound(simple_segment *sg) {
	uint64_t lb = sg->slpa;
	return lb;
}

static int level_seg_mgmt_search(segment *seg, uint64_t lpn, uint64_t *ppn, segment_param *sp, learned_mgmt *lm, simple_segment *lru_en)
{
	int seg_no = lpn / sp->mapping_per_page;
	simple_segment *sim_seg = seg->segment_head;
	int flag = 0;
	uint64_t lb, ub;
	uint64_t off_lpn = lpn - (seg_no * sp->mapping_per_page);

	if (seg == NULL) {
		return 2;
	}

	while (sim_seg) {
		lb = get_lower_lpn_bound(sim_seg);
		ub = get_upper_lpn_bound(sim_seg);
		if (off_lpn >= lb && off_lpn <= ub) {
			flag = segment_search_simple_segment(sim_seg, lpn, ppn, lm, lru_en);
			break;
		}
		sim_seg = sim_seg->next;
	}

	return flag;
}

static uint64_t all_seg_get_ppn(all_seg_mgmt *all_segs, segment_param *sp, uint64_t lpn, learned_mgmt *lm, simple_segment *lru_en)
{
	uint64_t ppn = 0;
	level_seg_mgmt *ls = all_segs->levels;
	int flag = false;
	int seg_no = lpn / sp->mapping_per_page;
	segment *sg = ls->level_seg[seg_no];

	while (sg) {
		flag = level_seg_mgmt_search(sg, lpn, &ppn, sp, lm, lru_en);
		if (flag == 1)
		{
			return ppn;
		}
		if (flag == 2)
		{
			return INVALID_VAL;
		}
		sg = sg->next;
	}
	return INVALID_VAL;
}

static uint64_t get_ppn(learned_mgmt *lm, uint64_t lpn, simple_segment *lru_en) {
	return all_seg_get_ppn(lm->all_segs, lm->sp, lpn, lm, lru_en);
}

static struct line *get_line(struct conv_ftl *conv_ftl, struct ppa *ppa)
{
	return &(conv_ftl->lm.lines[ppa->g.blk]);
}

static segment_param *segment_param_init(struct conv_ftl *conf_ftl)
{
	segment_param *sp = vmalloc(sizeof(segment_param));
	sp->buffer_len = 2048;
	sp->mapping_per_page = 256;
	sp->page_total_cnt = 67108864;
	sp->threshold = 10;
	sp->segment_cnt = sp->page_total_cnt / sp->mapping_per_page;

	return sp;
}

void LeastSquare(uint64_t *x, uint64_t *y, int num, int64_t *w_inter, int64_t *w_decimal, int64_t *b)
{
	uint64_t t1 = 0, t2 = 0, t3 = 0, t4 = 0, denom, numer, w_fixed;
	int i;

	for (i = 0; i < num; ++i) {
		t1 += x[i] * x[i];
		t2 += x[i];
		t3 += x[i] * y[i];
		t4 += y[i];
	}
	denom = t1 * num - t2 * t2;
	numer = t3 * num - t2 * t4;
	w_fixed = (numer * SCALE) / denom;

	*w_inter = w_fixed / SCALE;
	*w_decimal = w_fixed % SCALE;
	*b = (t1 * t4 - t2 * t3) / denom;
}	

static inline uint16_t find_cum_offset(struct offset_info *cp, int n, uint32_t lpn)
{
    int lo = 0, hi = n - 1;
    uint16_t result = 0;  // default: offset 0

    if (n > 0) {
    	while (lo <= hi) {
    	    int mid = (lo + hi) >> 1;

    	    if (cp[mid].start_lba <= lpn) {
    	        result = cp[mid].cum_offset;
    	        lo = mid + 1;
    	    } else {
    	        hi = mid - 1;
    	    }
    	}
    }
    return result;
}

static inline uint16_t find_cum_offset_cached(
    const struct offset_info *cp,
    int n,
    uint32_t lpn,
    uint16_t *last_idx)
{
    int idx = *last_idx;

    if (n <= 0)
        return 0;

    if (idx < 0)
        idx = 0;
    else if (idx >= n)
        idx = n - 1;

    /* Fast path: current entry still valid */
    if (cp[idx].start_lba <= lpn &&
        (idx == n - 1 || cp[idx + 1].start_lba > lpn)) {
        *last_idx = idx;
        return cp[idx].cum_offset;
    }

    /* Move forward if lpn tends to increase */
    if (cp[idx].start_lba <= lpn) {
        while (idx + 1 < n && cp[idx + 1].start_lba <= lpn)
            idx++;
        *last_idx = idx;
        return cp[idx].cum_offset;
    }

    /* Move backward if needed */
    while (idx > 0 && cp[idx].start_lba > lpn)
        idx--;

    if (cp[idx].start_lba > lpn) {
        *last_idx = 0;
        return 0;
    }

    *last_idx = idx;
    return cp[idx].cum_offset;
}

static void regression(simple_segment *sg, uint64_t *lpns, uint64_t *ppns, int len, learned_mgmt *lm, int seg_no)
{
	uint64_t k_inter, k_decimal, b;
	int i, flag = 1;
	uint64_t start_lpn = lpns[0];
	uint64_t start_ppn = ppns[0];
	uint64_t *off_x = vmalloc(sizeof(uint64_t) * TRAIN_LEN);
	uint64_t *off_y = vmalloc(sizeof(uint64_t) * TRAIN_LEN);
	uint64_t group_start = seg_no * lm->sp->mapping_per_page;
	uint16_t cum_offset = 0;
	segment_total_cnt++;
//	NVMEV_INFO("segment_total_cnt : %d\n", segment_total_cnt);
	for (i = 0; i < len; i++) {
		off_x[i] = lpns[i]-start_lpn;
#if LEAST_ENABLE
		if (sg->offset_info_cnt < 2) {
			cum_offset = find_cum_offset(sg->offset_info, sg->offset_info_cnt, lpns[i]);
		} else {
			cum_offset = find_cum_offset_cached(sg->offset_info,
                                 sg->offset_info_cnt,
                		 lpns[i], &cum_offset);
		}
		off_y[i] = ppns[i]-start_ppn-cum_offset;
#else
		off_y[i] = ppns[i]-start_ppn;
#endif
		if (i > 0 && flag) {
			if (off_x[i] - off_x[i-1] != 1)
				flag = 0;
		}
	}

	LeastSquare(off_x, off_y, len, &k_inter, &k_decimal, &b);
	
	sg->is_accurate = flag;
	
	if (!sg->is_accurate) {
		cr_bm *tmp_bm = vmalloc(sizeof(cr_bm));
		int pointer = 0;
		tmp_bm->record = vmalloc(sizeof(uint64_t) * len);
		for (i = 0; i < len; i++) {
			if (lpns[i] > 67108864) {
			}
			tmp_bm->record[pointer++] = lpns[i];
		}
		tmp_bm->cnt = len;
		tmp_bm->next = lm->crb->crb_unit[seg_no];
		tmp_bm->to_sm = sg;
		lm->crb->crb_unit[seg_no] = tmp_bm;
	}

	sg->k_inter = k_inter;
	sg->k_decimal = k_decimal;
	sg->len = lpns[len-1] - lpns[0];
	sg->slpa = lpns[0] - group_start;
	sg->inter = b + start_ppn;
	vfree(off_x);
	vfree(off_y);
}

static void segment_init(segment *sg, int no)
{
	sg->seg_cnt = 0;
	sg->segment_head = NULL;
	sg->segment_no = no;
}

static int segment_search_simple_segment(simple_segment *sg, uint64_t lpn, uint64_t *ppn, learned_mgmt *lm, simple_segment *lru_en)
{
	int flag = 0;
	segment_param *sp = lm->sp;
	int seg_no = lpn / sp->mapping_per_page;
	uint64_t group_start = seg_no * sp->mapping_per_page;
	uint64_t off_lpn = lpn - group_start;
	uint16_t cum_offset=0;
	if (sg->is_accurate == 1) {
#if LEAST_ENABLE
                cum_offset = find_cum_offset_cached(sg->offset_info, sg->offset_info_cnt, lpn, &cum_offset);
		*ppn = (off_lpn * sg->k_inter) + ((off_lpn * sg->k_decimal) / SCALE) + sg->inter + cum_offset;
#else
		*ppn = (off_lpn * sg->k_inter) + ((off_lpn * sg->k_decimal) / SCALE) + sg->inter;
#endif
		lru_en->inter = sg->inter;
		lru_en->is_accurate = sg->is_accurate;
		lru_en->k_inter = sg->k_inter;
		lru_en->k_decimal = sg->k_decimal;
		lru_en->len = sg->len;
		lru_en->slpa = sg->slpa;
		lru_en->next = sg->next;
#if 1
		//LEAST_ENABLE
		lru_en->offset_info_cnt = sg->offset_info_cnt;
		memcpy(lru_en->offset_info, sg->offset_info, sizeof(struct offset_info) * MAX_OFFSET_INFO_CNT);	
#endif
		flag = 1;
	} else {
		cr_bm *tmp = lm->crb->crb_unit[seg_no];
		int i;
		while (tmp) {
			for (i = 0; i < tmp->cnt; i++) {
				if (tmp->record[i] == lpn) {
					flag = 1;
					break;
				}
			}
			if (flag)
				break;
			tmp = tmp->next;
		}
		if (flag) {
			simple_segment *crb_sm = tmp->to_sm;
#if LEAST_ENABLE
			cum_offset = find_cum_offset_cached(sg->offset_info, sg->offset_info_cnt, lpn, &cum_offset);
			*ppn = (crb_sm->k_inter * off_lpn) + ((crb_sm->k_decimal * off_lpn) / SCALE) + crb_sm->inter + cum_offset;
#else
			*ppn = (crb_sm->k_inter * off_lpn) + ((crb_sm->k_decimal * off_lpn) / SCALE) + crb_sm->inter;
#endif
			memcpy(lru_en, crb_sm, sizeof(struct simple_segment));
		}
	}
	return flag;
}

static segment *segment_insert_simple_segment(segment *sg, simple_segment *new_seg, int len)
{
	uint64_t start_lpn = get_lower_lpn_bound(new_seg);
	uint64_t end_lpn = get_upper_lpn_bound(new_seg);
	if (sg->segment_head == NULL) {
		sg->segment_head = new_seg;
		new_seg->next = NULL;
	} else {
		uint64_t sg_lb = get_lower_lpn_bound(sg->segment_head);
		simple_segment *p = sg->segment_head;
		simple_segment *q = sg->segment_head->next;
		if (end_lpn < sg_lb) {
			new_seg->next = sg->segment_head;
			sg->segment_head = new_seg;

			return NULL;
		}
		while (q) {
			uint64_t p_ub = get_upper_lpn_bound(p);
			uint64_t q_lb = get_lower_lpn_bound(q);
			uint64_t q_ub = get_upper_lpn_bound(q);

			if(end_lpn < q_lb && start_lpn > p_ub) {
				new_seg->next = q;
				p->next = new_seg;
				break;
			} else if(start_lpn > q_ub) {
				q = q->next;
				p = p->next;
				if (q == NULL) {
					p->next = new_seg;
					break;
				}
			} else {
				return sg;
			}
		}
	}
	
	return NULL;
}

static void get_valid_lpns(segment *seg, uint8_t *valid_lpns, int seg_no, segment_param *sp, learned_mgmt *lm)
{
	simple_segment *sm = seg->segment_head;
	uint64_t slpa = seg_no * sp->mapping_per_page;
	int i;
	conflict_resolution_buffer *crb = lm->crb;

	while (sm) {
		if (sm->is_accurate) {
			for(i = sm->slpa; i < sm->slpa + sm->len; i++) {
				valid_lpns[i] = 1;
			}
		} else {
			if (crb->crb_unit[seg_no]) {
				cr_bm *tmp = crb->crb_unit[seg_no];
				while (tmp->to_sm != sm) {
					tmp = tmp->next;
				}

				for (i = 0; i < tmp->cnt; i++) {
					if (tmp->record[i] - slpa < 256)
						valid_lpns[tmp->record[i] - slpa] = 0;
				}
			}
		}
		sm = sm->next;
	}
}

static level_seg_mgmt *level_segment_init(segment_param *sp)
{
	int i;
	level_seg_mgmt *lsegm = vmalloc(sizeof(level_seg_mgmt));
	lsegm->level_seg = vmalloc(sizeof(segment *) * sp->segment_cnt);

	for(i = 0; i < sp->segment_cnt; i++) {
		lsegm->level_seg[i] = NULL;
	}

	lsegm->next = NULL;
	lsegm->valid_cnt = 0;

	return lsegm;
}

static int level_seg_mgmt_insert(simple_segment *new_sim_seg, level_seg_mgmt *lsegm, uint64_t *lpns, uint64_t *ppns, int len, segment_param *sp, learned_mgmt *lm)
{
	int seg_no = lpns[0] / sp->mapping_per_page;
	segment *target_seg, *ret;
	//simple_segment *new_sim_seg;

	if (lsegm->level_seg[seg_no] == NULL) {
		target_seg = vmalloc(sizeof(segment));
		segment_init(target_seg, seg_no);
		lsegm->level_seg[seg_no] = target_seg;
	} else {
		target_seg = lsegm->level_seg[seg_no];
	}
//	new_sim_seg = vmalloc(sizeof(simple_segment));
	regression(new_sim_seg, lpns, ppns, len, lm, seg_no);

	ret = segment_insert_simple_segment(target_seg, new_sim_seg, len);
#if 0
	pr_info("seg_no : %d | target_seg->segment_no : %d | target_seg->seg_cnt : %d",
			seg_no, target_seg->segment_no, target_seg->seg_cnt);
	pr_info("slpa : %llu | len : %d | k_inter : %llu | k_decimal : %llu | inter : %llu",
			new_sim_seg->slpa, new_sim_seg->len, new_sim_seg->k_inter, new_sim_seg->k_decimal, new_sim_seg->inter);
#endif
	if (ret) {
		segment *new_seg = vmalloc(sizeof(segment));
		new_seg->segment_head = new_sim_seg;
		lsegm->level_seg[seg_no] = new_seg;
		new_seg->next = ret;
		lm->all_segs->level_cnt[seg_no]++;

		return 1;
	}

	return 0;
}

static all_seg_mgmt *all_seg_mgmt_init(segment_param *sp)
{
	int i;
	all_seg_mgmt *ret = vmalloc(sizeof(all_seg_mgmt));

	ret->levels = level_segment_init(sp);
	ret->level_cnt = vmalloc(sizeof(uint64_t) * sp->segment_cnt);
	for (i = 0; i < sp->segment_cnt; i++)
		ret->level_cnt[i] = 1;

	return ret;
}

static void all_seg_mgmt_insert_mappings(simple_segment *new_sim_seg, all_seg_mgmt *all_segs, segment_param *sp, uint64_t *lpns, uint64_t *ppns, int len, learned_mgmt *lm)
{
	level_seg_mgmt_insert(new_sim_seg, all_segs->levels, lpns, ppns, len, sp, lm);
}

static void delete_seg(learned_mgmt *lm, segment_param *sp, segment *seg, int seg_no, int *delete_cnt)
{
	simple_segment *sm = seg->segment_head;
	conflict_resolution_buffer *crb = lm->crb;
	simple_segment *tmp;

	while (sm) {
		if (!sm->is_accurate) {
			cr_bm *tmp_c = crb->crb_unit[seg_no];
			cr_bm *prev = crb->crb_unit[seg_no];
			bool wh_flag = false;

			while (tmp_c->to_sm != sm) {
				wh_flag = true;
				if (tmp_c == prev)
					tmp_c = tmp_c->next;
				else {
					tmp_c = tmp_c->next;
					prev = prev->next;
				}
			}

			if (!wh_flag) {
				crb->crb_unit[seg_no] = tmp_c->next;
				vfree(tmp_c);
			} else {
				prev->next = tmp_c->next;
				vfree(tmp_c);
			}

		}
		tmp = sm;
		sm = sm->next;
		(*delete_cnt)++;
		vfree(tmp);
	}
}

static void compact(struct ssd* ssd, learned_mgmt *lm)
{
	uint8_t get_lpns[256];
	uint8_t get_second_lpns[256];
	int i, k, delete_cnt = 0;
	segment_param *sp = lm->sp;
	segment *valid_seg, *prev_seg;
	for (i = 0; i < sp->segment_cnt; i++) {
		if (lm->all_segs->levels->level_seg[i]) {
			memset(get_lpns, 0, sizeof(get_lpns));
			memset(get_second_lpns, 0, sizeof(get_second_lpns));
			valid_seg = lm->all_segs->levels->level_seg[i];
			prev_seg = lm->all_segs->levels->level_seg[i];
			get_valid_lpns(valid_seg, get_lpns, i, sp, lm);
			valid_seg = valid_seg->next;
			while (valid_seg) {
				bool delete_flag = true;
				get_valid_lpns(valid_seg, get_second_lpns, i, sp, lm);

				for (k = 0; k < 256; k++) {
					if (get_second_lpns[k] == 1 && get_lpns[k] == 0) {
						get_lpns[k] = 1;
						delete_flag = false;
					}
				}
				memset(get_second_lpns, 0, sizeof(get_second_lpns));
				if (delete_flag) {
					segment *tmp = valid_seg;
					prev_seg->next = valid_seg->next;
					valid_seg = valid_seg->next;
					delete_seg(lm, sp, tmp, i, &delete_cnt);
				} else {
					prev_seg = prev_seg->next;
					valid_seg = valid_seg->next;
				}
			}
		}
	}
}

static void CRB_init(learned_mgmt *lm)
{
	int i;
	lm->crb->crb_unit = vmalloc(sizeof(uint8_t *) * lm->sp->segment_cnt);
	for (i = 0; i < lm->sp->segment_cnt; i++)
		lm->crb->crb_unit[i] = NULL;
}

static learned_mgmt *learned_segments_init(struct conv_ftl *conv_ftl)
{
	learned_mgmt *lm = vmalloc(sizeof(learned_mgmt));
	lm->sp = segment_param_init(conv_ftl);
	lm->all_segs = all_seg_mgmt_init(lm->sp);
	lm->crb = vmalloc(sizeof(conflict_resolution_buffer));
	CRB_init(lm);
	lm->bitmap = vmalloc(sizeof(uint16_t) * conv_ftl->ssd->sp.tt_pgs);
	memset(lm->bitmap, 0, sizeof(uint16_t) * conv_ftl->ssd->sp.tt_pgs);

	return lm;
}

static void flush_lpn_ppn_mappings(simple_segment *new_sim_seg, learned_mgmt *lm, uint64_t *lpns, uint64_t *ppns, int len)
{
	all_seg_mgmt_insert_mappings(new_sim_seg, lm->all_segs, lm->sp, lpns, ppns, len, lm);
}

static int findPos(uint64_t *a, int low, int high)
{
	uint64_t val = a[low];
	while (low < high) {
		while (low < high && a[high] >= val) {
			--high;
		}
		a[low] = a[high];

		while (low < high && a[low] <= val) {
			++low;
		}
		a[high] = a[low];
	}
	a[low] = val;
	return low;
}

void quick_sort(uint64_t *a, int low, int high)
{
	int pos;
	if (low < high) {
		pos = findPos(a, low, high);
		quick_sort(a, low, pos - 1);
		quick_sort(a, pos + 1, high);
	}
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t va = *(const uint64_t *)a;
    uint64_t vb = *(const uint64_t *)b;

    if (va < vb) return -1;
    if (va > vb) return 1;
    return 0;
}

static void GC_flush(struct conv_ftl *conv_ftl, uint64_t *buffer_lpns, int pointer)
{
	learned_mgmt *lm = conv_ftl->lem;
	struct ssd *ssd = conv_ftl->ssd;
	struct ssdparams *sp = &ssd->sp;
	const int buffer_size = pointer;
	const int gtd_cnt = ssd->sp.tt_gtd_size;
	struct ppa ppa;
	int threshold = lm->sp->threshold;
	struct ppa *wppa = vmalloc(sizeof(struct ppa) * buffer_size);
	uint64_t *vppn = vmalloc(sizeof(uint64_t) * buffer_size);
	uint64_t *lpns = vmalloc(sizeof(uint64_t) * buffer_size);
	uint64_t *gtd_to_update = vmalloc(sizeof(uint64_t) * gtd_cnt);
	int i, gtd_index, last_pointer = 0;
	
	int j;
	uint64_t temp_lpn;
	uint16_t temp_dummy_length;
	struct ppa temp_ppa;

	memset(gtd_to_update, 0, sizeof(uint64_t) * gtd_cnt);

	sort(buffer_lpns, pointer, sizeof(uint64_t), cmp_u64, NULL);
	for (i = 0; i < buffer_size; i++) {
		lpns[i] = buffer_lpns[i];
		wppa[i] = get_new_page(conv_ftl, GC_IO);
		set_maptbl_ent(conv_ftl, lpns[i], &wppa[i]);
		set_rmap_ent(conv_ftl, lpns[i], &wppa[i]);
		mark_page_valid(conv_ftl, &wppa[i]);
		advance_write_pointer(conv_ftl, GC_IO);
		vppn[i] = ppa2vppn(ssd, &wppa[i]);
		gtd_index = ssd->buffer_lpns[i] / ssd->sp.ents_per_pg;
		gtd_to_update[gtd_index] = ssd->buffer_lpns[i];
	}

	for (i = 0; i < gtd_cnt; i++) {
		if (gtd_to_update[i] != 0) {
			uint64_t tvpn = gtd_to_update[i] / sp->ents_per_pg;
			ppa = get_gtd_ent(conv_ftl, tvpn);
			if (!mapped_ppa(&ppa) || !valid_ppa(conv_ftl, &ppa)) {
				translation_page_new_write(conv_ftl, tvpn);
			} else {
				translation_page_read_no_req(conv_ftl, &ppa);
				translation_page_write_via_tvpn(conv_ftl, &ppa, tvpn);
			}
		}
	}

	for (i = 0; i < buffer_size; i++) {
		struct nand_cmd gcr;
		gcr.type = GC_IO;
		gcr.cmd = NAND_READ;
		gcr.stime = 0;
		gcr.ppa = &wppa[i];
		ssd_advance_nand(ssd, &gcr);
	}

	for (i = 0; i < buffer_size; i++) {
		lm->bitmap[lpns[i]] = 1;
		if (i > 0) {
			int len = i - last_pointer;
			if (len > 1) {
				if (lpns[i] - lpns[i-1] > threshold || (i - last_pointer >= TRAIN_LEN) || i == buffer_size - 1) {
					uint64_t *new_ppn, *new_lpn;
					simple_segment *new_sim_seg;
					new_ppn = vmalloc(sizeof(uint64_t) * len);
					new_lpn = vmalloc(sizeof(uint64_t) * len);
					
					memcpy(new_ppn, vppn + last_pointer, sizeof(uint64_t) * len);
					memcpy(new_lpn, lpns + last_pointer, sizeof(uint64_t) * len);

					flush_lpn_ppn_mappings(new_sim_seg, lm, new_lpn, new_ppn, len);

					vfree(new_lpn);
					vfree(new_ppn);
	
					last_pointer = i;
				}
			}
		}
	}

	vfree(wppa);
	vfree(vppn);
	vfree(lpns);
	vfree(gtd_to_update);
}

static uint64_t buffer_flush(struct conv_ftl *conv_ftl, struct nvmev_request *req)
{
	learned_mgmt *lm = conv_ftl->lem;
	struct ssd *ssd = conv_ftl->ssd;
	struct ssdparams *sp = &ssd->sp;
	const int buffer_size = ssd->sp.buffer_size;
	const int gtd_cnt = ssd->sp.tt_gtd_size;
	struct ppa ppa;
	uint64_t sublat = 0, maxlat = 0;
	int threshold = lm->sp->threshold;
	struct ppa *wppa = vmalloc(sizeof(struct ppa) * buffer_size);
	uint64_t *vppn = vmalloc(sizeof(uint64_t) * buffer_size);
	uint64_t *lpns = vmalloc(sizeof(uint64_t) * buffer_size);
	uint64_t *gtd_to_update = vmalloc(sizeof(uint64_t) * gtd_cnt);
	int i, gtd_index, last_pointer = 0;

	int j,k=0, dummy_idx = 0;
	uint64_t temp_lpn;
	uint16_t temp_dummy_length;
	uint16_t temp_offset = 0;
	struct ppa temp_ppa;

	memset(gtd_to_update, 0, sizeof(uint64_t) * gtd_cnt);
	sort(ssd->buffer_lpns, sp->buffer_size, sizeof(uint64_t), cmp_u64, NULL);
	for (i = 0; i < buffer_size; i++) {
		lpns[i] = ssd->buffer_lpns[i];
		wppa[i] = get_new_page(conv_ftl, USER_IO);
		set_maptbl_ent(conv_ftl, lpns[i], &wppa[i]);
		set_rmap_ent(conv_ftl, lpns[i], &wppa[i]);
		mark_page_valid(conv_ftl, &wppa[i]);
		advance_write_pointer(conv_ftl, USER_IO);
		vppn[i] = ppa2vppn(ssd, &wppa[i]);
		gtd_index = ssd->buffer_lpns[i] / ssd->sp.ents_per_pg;
		gtd_to_update[gtd_index] = ssd->buffer_lpns[i];
#if DUMMY_ENABLE
		if (dummy_idx == 0 && i < buffer_size - 2) {	
			if (get_random_u32() % 200 < 0) {
				spo_cnt++;
				spo_dummy_write(conv_ftl);
				dummy_idx = i;
			}
		}
		if (dummy_idx != 0) {
			dummy_idx = 0;
		}
#endif
	}
	for (i = 0; i < gtd_cnt; i++) {
		if (gtd_to_update[i] != 0) {
			uint64_t tvpn = gtd_to_update[i] / sp->ents_per_pg;
			ppa = get_gtd_ent(conv_ftl, tvpn);
			if (!mapped_ppa(&ppa) || !valid_ppa(conv_ftl, &ppa)) {
				translation_page_new_write(conv_ftl, tvpn);
			} else {
				translation_page_read_no_req(conv_ftl, &ppa);
				translation_page_write_via_tvpn(conv_ftl, &ppa, tvpn);
			}
		}
	}

	for (i = 0; i < buffer_size; i++) {
		if(req == NULL) {
			struct nand_cmd gcr;
			gcr.type = USER_IO;
			gcr.cmd = NAND_READ;
			gcr.stime = 0;
			gcr.ppa = &wppa[i];
			ssd_advance_nand(ssd, &gcr);
		} else {
			struct nand_cmd srd;
			srd.type = USER_IO;
			srd.cmd = NAND_WRITE;
			srd.stime = req->nsecs_start;
			srd.ppa = &wppa[i];
			sublat = ssd_advance_nand(ssd, &srd);
			if (sublat > maxlat) maxlat = sublat;
		}
	}

	for (i = 0; i < buffer_size; i++) {	
		lm->bitmap[lpns[i]] = 1;
	}
	for (i = 0; i < buffer_size; i++) {
		if (i > 0) {
			int len = i - last_pointer;
			if (len > 1) {
				if (lpns[i] - lpns[i-1] > threshold || (i - last_pointer >= TRAIN_LEN) || i == buffer_size - 1
						|| lpns[i] / lm->sp->mapping_per_page != lpns[i-1] / lm->sp->mapping_per_page) {
					uint64_t *new_ppn, *new_lpn;
					if(len > 256) {
						//printf(“1\n”);
					}
					new_ppn = vmalloc(sizeof(uint64_t) * len);
					new_lpn = vmalloc(sizeof(uint64_t) * len);
					
					memcpy(new_ppn, vppn + last_pointer, sizeof(uint64_t) * len);
					memcpy(new_lpn, lpns + last_pointer, sizeof(uint64_t) * len);
					
					simple_segment *new_sim_seg = vmalloc(sizeof(simple_segment));
					new_sim_seg->offset_info_cnt = 0;
//					new_sim_seg->offset_info = kmalloc(sizeof(struct offset_info) * TRAIN_LEN, GFP_KERNEL);
#if LEAST_ENABLE
					temp_dummy_length = 0;
					temp_offset = 0;
					for(int l = 1; l < len; l++) {
						if (new_lpn[l] - 1 == new_lpn[l-1] && new_ppn[l] - 1 != new_ppn[l-1]) {
							if (new_sim_seg->offset_info_cnt > 0) {
								temp_dummy_length = new_sim_seg->offset_info[new_sim_seg->offset_info_cnt - 1].cum_offset;
							} else {
								temp_dummy_length = 0;
							}
							for (j = 1; ; j++) {
								temp_ppa = vppn2ppa(ssd, new_ppn[l]-j);
								temp_lpn = get_rmap_ent(conv_ftl, &temp_ppa);

								if (temp_lpn == SPO_ALIGN_PAGE) {
									temp_dummy_length++;
								} else if (temp_lpn == new_lpn[l-1]) {
									if (temp_dummy_length > BITMAP_MAX) {
										if (l - temp_offset > 1) {	
											flush_lpn_ppn_mappings(new_sim_seg, lm, new_lpn + temp_offset, new_ppn + temp_offset, l - temp_offset + 1);
											new_sim_seg = vmalloc(sizeof(simple_segment));
											new_sim_seg->offset_info_cnt = 0;
//											new_sim_seg->offset_info = kmalloc(sizeof(struct offset_info) * TRAIN_LEN, GFP_KERNEL);
										}
										temp_offset = l;
										temp_dummy_length = 0;
									} else {
										new_sim_seg->offset_info[new_sim_seg->offset_info_cnt].start_lba = new_lpn[l];
										new_sim_seg->offset_info[new_sim_seg->offset_info_cnt].cum_offset = temp_dummy_length;
										new_sim_seg->offset_info_cnt++;
									}
									while (1) {
										if (new_lpn[l] + 1 == new_lpn[l+1] && new_ppn[l] + 1 == new_ppn[l+1]) {
											l++;
										} else {
											break;
										}
									}
									if (new_sim_seg->offset_info_cnt >= MAX_OFFSET_INFO_CNT) {	
										break;
										//flush_lpn_ppn_mappings(new_sim_seg, lm, new_lpn + temp_offset, new_ppn + temp_offset, l - temp_offset + 1);
										//new_sim_seg = vmalloc(sizeof(simple_segment));
										//new_sim_seg->offset_info_cnt = 0;
										//temp_offset = l + 1;
									}
								} else {
									break;
								}
							}
						}
						if (new_sim_seg->offset_info_cnt >= MAX_OFFSET_INFO_CNT) {
							len = l + 1;
							i = len + last_pointer;
							break;
						}
					}
#endif
					if (len - temp_offset > 1) {
						flush_lpn_ppn_mappings(new_sim_seg, lm, new_lpn + temp_offset, new_ppn + temp_offset, len - temp_offset);
					}
					vfree(new_lpn);
					vfree(new_ppn);
	
					last_pointer = i;
				}
			}
		}
	}
//	NVMEV_INFO("write_cnt:		%lld\n", write_cnt);
//	NVMEV_INFO("SPO_cnt  :		%lld\n", spo_cnt);


	vfree(wppa);
	vfree(vppn);
	vfree(lpns);
	vfree(gtd_to_update);
	return maxlat;
}

static void spo_dummy_write(struct conv_ftl *conv_ftl)
{
	int i = 0, max_dummy_cnt;
	struct ssd *ssd = conv_ftl->ssd;
	struct ssdparams *sp = &ssd->sp;
	struct ppa *tempppa;

	max_dummy_cnt = 1;// sp->nchs * 2;
	tempppa	= vmalloc(sizeof(struct ppa) * max_dummy_cnt);

	for (i = 0; i < max_dummy_cnt; i++) {
		tempppa[i] = get_new_page(conv_ftl, USER_IO);
		if (i > sp->nchs && tempppa[i].g.ch == 0) {
			break;
		}
		set_rmap_ent(conv_ftl, SPO_ALIGN_PAGE, &tempppa[i]);
		mark_page_valid(conv_ftl, &tempppa[i]);
		advance_write_pointer(conv_ftl, USER_IO);
	}
}

void count_segments(struct conv_ftl *conv_ftl)
{
	struct ssd *ssd = conv_ftl->ssd;
	learned_mgmt *lm = conv_ftl->lem;
	int cnt = 0, i = 0;
	int accu_cnt = 0;
	int null_cnt = 0;
	int crb_cnt = 0;
	int crb_index_cnt = 0;
	conflict_resolution_buffer *crb;
	
	for (i = 0; i < lm->sp->segment_cnt; i++) {
		if (lm->all_segs->levels->level_seg[i]) {
			segment *seg = lm->all_segs->levels->level_seg[i];
			while (seg) {
				simple_segment *sm = seg->segment_head;
				while (sm) {
					if (sm->is_accurate)
						accu_cnt++;
					else
						cnt++;
					sm = sm->next;
				}
				seg = seg->next;
			}
		} else {
			null_cnt++;
		}
	}
	crb = lm->crb;
	for (i = 0; i < lm->sp->segment_cnt; i++) {
		cr_bm *cb = crb->crb_unit[i];

		while (cb) {
			crb_cnt++;
			crb_index_cnt += cb->cnt;
			cb = cb->next;
		}
	}
}

/* update SSD status about one page from PG_VALID -> PG_VALID */
static void mark_page_invalid(struct conv_ftl *conv_ftl, struct ppa *ppa)
{
	struct ssdparams *spp = &conv_ftl->ssd->sp;
	struct line_mgmt *lm = &conv_ftl->lm;
	struct nand_block *blk = NULL;
	struct nand_page *pg = NULL;
	bool was_full_line = false;
	struct line *line;

	/* update corresponding page status */
	pg = get_pg(conv_ftl->ssd, ppa);
	NVMEV_ASSERT(pg->status == PG_VALID);
	pg->status = PG_INVALID;

	/* update corresponding block status */
	blk = get_blk(conv_ftl->ssd, ppa);
	NVMEV_ASSERT(blk->ipc >= 0 && blk->ipc < spp->pgs_per_blk);
	blk->ipc++;
	NVMEV_ASSERT(blk->vpc > 0 && blk->vpc <= spp->pgs_per_blk);
	blk->vpc--;

	/* update corresponding line status */
	line = get_line(conv_ftl, ppa);
	NVMEV_ASSERT(line->ipc >= 0 && line->ipc < spp->pgs_per_line);
	if (line->vpc == spp->pgs_per_line) {
		NVMEV_ASSERT(line->ipc == 0);
		was_full_line = true;
	}
	line->ipc++;
	NVMEV_ASSERT(line->vpc > 0 && line->vpc <= spp->pgs_per_line);
	/* Adjust the position of the victime line in the pq under over-writes */
	if (line->pos) {
		/* Note that line->vpc will be updated by this call */
		pqueue_change_priority(lm->victim_line_pq, line->vpc - 1, line);
	} else {
		line->vpc--;
	}

	if (was_full_line) {
		/* move line: "full" -> "victim" */
		list_del_init(&line->entry);
		lm->full_line_cnt--;
		pqueue_insert(lm->victim_line_pq, line);
		lm->victim_line_cnt++;
	}
}

static void mark_page_valid(struct conv_ftl *conv_ftl, struct ppa *ppa)
{
	struct ssdparams *spp = &conv_ftl->ssd->sp;
	struct nand_block *blk = NULL;
	struct nand_page *pg = NULL;
	struct line *line;

	/* update page status */
	pg = get_pg(conv_ftl->ssd, ppa);
	NVMEV_ASSERT(pg->status == PG_FREE);
	pg->status = PG_VALID;

	/* update corresponding block status */
	blk = get_blk(conv_ftl->ssd, ppa);
	NVMEV_ASSERT(blk->vpc >= 0 && blk->vpc < spp->pgs_per_blk);
	blk->vpc++;

	/* update corresponding line status */
	line = get_line(conv_ftl, ppa);
	NVMEV_ASSERT(line->vpc >= 0 && line->vpc < spp->pgs_per_line);
	line->vpc++;
}

static void mark_block_free(struct conv_ftl *conv_ftl, struct ppa *ppa)
{
	struct ssdparams *spp = &conv_ftl->ssd->sp;
	struct nand_block *blk = get_blk(conv_ftl->ssd, ppa);
	struct nand_page *pg = NULL;
	int i;

	for (i = 0; i < spp->pgs_per_blk; i++) {
		/* reset page status */
		pg = &blk->pg[i];
		NVMEV_ASSERT(pg->nsecs == spp->secs_per_pg);
		pg->status = PG_FREE;
	}

	/* reset block status */
	NVMEV_ASSERT(blk->npgs == spp->pgs_per_blk);
	blk->ipc = 0;
	blk->vpc = 0;
	blk->erase_cnt++;
}

static struct cmt_entry *cmt_hit(struct conv_ftl *conv_ftl, uint64_t lpn)
{
	struct cmt_mgmt *cm = &conv_ftl->cm;
	struct cmt_entry *cmt_entry = NULL;
	struct hash_table *ht = &cm->ht;

	cmt_entry = find_hash_entry(ht, lpn);
	if (cmt_entry != NULL) {
		list_del_init(&cmt_entry->entry);
		list_add(&cmt_entry->entry, &cm->cmt_entry_list);
	}

	return cmt_entry;
}

static void gc_read_page(struct conv_ftl *conv_ftl, struct ppa *ppa)
{
	struct ssdparams *spp = &conv_ftl->ssd->sp;
	struct convparams *cpp = &conv_ftl->cp;
	/* advance conv_ftl status, we don't care about how long it takes */
	if (cpp->enable_gc_delay) {
		struct nand_cmd gcr = {
			.type = GC_IO,
			.cmd = NAND_READ,
			.stime = 0,
			.xfer_size = spp->pgsz,
			.interleave_pci_dma = false,
			.ppa = ppa,
		};
		ssd_advance_nand(conv_ftl->ssd, &gcr);
	}
}

/* move valid page data (already in DRAM) from victim line to a new page */
static uint64_t gc_write_page(struct conv_ftl *conv_ftl, struct ppa *old_ppa)
{
	struct ssdparams *spp = &conv_ftl->ssd->sp;
	struct convparams *cpp = &conv_ftl->cp;
	struct ppa new_ppa;
	uint64_t lpn = get_rmap_ent(conv_ftl, old_ppa);

	NVMEV_ASSERT(valid_lpn(conv_ftl, lpn));
	new_ppa = get_new_page(conv_ftl, GC_IO);
	/* update maptbl */
	set_maptbl_ent(conv_ftl, lpn, &new_ppa);
	/* update rmap */
	set_rmap_ent(conv_ftl, lpn, &new_ppa);

	mark_page_valid(conv_ftl, &new_ppa);

	/* need to advance the write pointer here */
	advance_write_pointer(conv_ftl, GC_IO);

	if (cpp->enable_gc_delay) {
		struct nand_cmd gcw = {
			.type = GC_IO,
			.cmd = NAND_NOP,
			.stime = 0,
			.interleave_pci_dma = false,
			.ppa = &new_ppa,
		};
		if (last_pg_in_wordline(conv_ftl, &new_ppa)) {
			gcw.cmd = NAND_WRITE;
			gcw.xfer_size = spp->pgsz * spp->pgs_per_oneshotpg;
		}

		ssd_advance_nand(conv_ftl->ssd, &gcw);
	}

	/* advance per-ch gc_endtime as well */
#if 0
	new_ch = get_ch(conv_ftl, &new_ppa);
	new_ch->gc_endtime = new_ch->next_ch_avail_time;

	new_lun = get_lun(conv_ftl, &new_ppa);
	new_lun->gc_endtime = new_lun->next_lun_avail_time;
#endif

	return 0;
}

static uint64_t gc_translation_page_write(struct conv_ftl *conv_ftl, struct ppa *old_ppa)
{
	struct ppa new_ppa;
	struct nand_lun *new_lun;
	uint64_t tvpn = get_rmap_ent(conv_ftl, old_ppa);
	int i = 0;
	NVMEV_ASSERT(valid_lpn(conv_ftl, tvpn));

	new_ppa = get_new_trans_page(conv_ftl, GC_IO);
	set_gtd_ent(conv_ftl, tvpn, &new_ppa);
	set_rmap_ent(conv_ftl, tvpn, &new_ppa);
	mark_page_valid(conv_ftl, &new_ppa);
	
	advance_trans_write_pointer(conv_ftl, GC_IO);
	
	if (conv_ftl->cp.enable_gc_delay) {
		struct nand_cmd gcw;
		gcw.type = GC_IO;
		gcw.cmd = NAND_WRITE;
		gcw.stime = 0;
		gcw.ppa = &new_ppa;
		ssd_advance_nand(conv_ftl->ssd, &gcw);
	}
	
	new_lun = get_lun(conv_ftl->ssd, &new_ppa);
	new_lun->gc_endtime = new_lun->next_lun_avail_time;
	
	return 0;
}

static struct line *select_victim_line(struct conv_ftl *conv_ftl, bool force)
{
	struct ssdparams *spp = &conv_ftl->ssd->sp;
	struct line_mgmt *lm = &conv_ftl->lm;
	struct line *victim_line = NULL;

	victim_line = pqueue_peek(lm->victim_line_pq);
	if (!victim_line) {
		return NULL;
	}

	if (!force && (victim_line->vpc > (spp->pgs_per_line / 8))) {
		return NULL;
	}

	pqueue_pop(lm->victim_line_pq);
	victim_line->pos = 0;
	lm->victim_line_cnt--;

	/* victim_line is a danggling node now */
	return victim_line;
}

/* here ppa identifies the block we want to clean */
static void clean_one_block(struct conv_ftl *conv_ftl, struct ppa *ppa, uint64_t *valid_lpns, int *pointer)
{
	struct ssdparams *spp = &conv_ftl->ssd->sp;
	struct nand_page *pg_iter = NULL;
	int cnt = 0;
	int pg;
	uint64_t lpn;

	for (pg = 0; pg < spp->pgs_per_blk; pg++) {
		ppa->g.pg = pg;
		pg_iter = get_pg(conv_ftl->ssd, ppa);
		/* there shouldn't be any free page in victim blocks */
		NVMEV_ASSERT(pg_iter->status != PG_FREE);
		if (pg_iter->status == PG_VALID) {
			gc_read_page(conv_ftl, ppa);
			/* delay the maptbl update until "write" happens */
			//gc_write_page(conv_ftl, ppa);
			lpn = get_rmap_ent(conv_ftl, ppa);
			valid_lpns[(*pointer)++] = lpn;
			cnt++;
		}
	}

	NVMEV_ASSERT(get_blk(conv_ftl->ssd, ppa)->vpc == cnt);
}

static void clean_one_trans_block(struct conv_ftl *conv_ftl, struct ppa *ppa)
{
	struct ssdparams *spp = &conv_ftl->ssd->sp;
	struct nand_page *pg_iter = NULL;
	int cnt = 0;
	int pg = 0;
	uint64_t lpn;

	for (pg = 0; pg < spp->pgs_per_blk; pg++) {
		ppa->g.pg = pg;
		pg_iter = get_pg(conv_ftl->ssd, ppa);
		NVMEV_ASSERT(pg_iter->status != PG_FREE);
		if (pg_iter->status == PG_VALID) {
			gc_read_page(conv_ftl, ppa);
			lpn = get_rmap_ent(conv_ftl, ppa);
			if (ppa2pgidx(conv_ftl, ppa) != ppa2pgidx(conv_ftl, &conv_ftl->maptbl[lpn])) {
				gc_translation_page_write(conv_ftl, ppa);
			}
			cnt++;
		}
	}

	NVMEV_ASSERT(get_blk(conv_ftl->ssd, ppa)->vpc == cnt);
}

/* here ppa identifies the block we want to clean */
static void clean_one_flashpg(struct conv_ftl *conv_ftl, struct ppa *ppa)
{
	struct ssdparams *spp = &conv_ftl->ssd->sp;
	struct convparams *cpp = &conv_ftl->cp;
	struct nand_page *pg_iter = NULL;
	int cnt = 0, i = 0;
	uint64_t completed_time = 0;
	struct ppa ppa_copy = *ppa;

	for (i = 0; i < spp->pgs_per_flashpg; i++) {
		pg_iter = get_pg(conv_ftl->ssd, &ppa_copy);
		/* there shouldn't be any free page in victim blocks */
		NVMEV_ASSERT(pg_iter->status != PG_FREE);
		if (pg_iter->status == PG_VALID)
			cnt++;

		ppa_copy.g.pg++;
	}

	ppa_copy = *ppa;

	if (cnt <= 0)
		return;

	if (cpp->enable_gc_delay) {
		struct nand_cmd gcr = {
			.type = GC_IO,
			.cmd = NAND_READ,
			.stime = 0,
			.xfer_size = spp->pgsz * cnt,
			.interleave_pci_dma = false,
			.ppa = &ppa_copy,
		};
		completed_time = ssd_advance_nand(conv_ftl->ssd, &gcr);
	}

	for (i = 0; i < spp->pgs_per_flashpg; i++) {
		pg_iter = get_pg(conv_ftl->ssd, &ppa_copy);

		/* there shouldn't be any free page in victim blocks */
		if (pg_iter->status == PG_VALID) {
			/* delay the maptbl update until "write" happens */
			gc_write_page(conv_ftl, &ppa_copy);
		}

		ppa_copy.g.pg++;
	}
}

static void mark_line_free(struct conv_ftl *conv_ftl, struct ppa *ppa)
{
	struct line_mgmt *lm = &conv_ftl->lm;
	struct line *line = get_line(conv_ftl, ppa);
	line->ipc = 0;
	line->vpc = 0;
	line->type = NONE;
	/* move this line to free line list */
	list_add_tail(&line->entry, &lm->free_line_list);
	lm->free_line_cnt++;
}

static int do_gc(struct conv_ftl *conv_ftl, bool force)
{
	struct line *victim_line = NULL;
	struct ssdparams *spp = &conv_ftl->ssd->sp;
	struct ppa ppa;
	uint64_t *valid_lpns = vmalloc(sizeof(uint64_t) * 512);
	int pointer = 0;
	int ch, lun;
	victim_line = select_victim_line(conv_ftl, force);
	if (!victim_line) {
		pr_info("do_gc : null victim line\n");
		return -1;
	}
	ppa.g.blk = victim_line->id;
	NVMEV_DEBUG_VERBOSE("GC-ing line:%d,ipc=%d(%d),victim=%d,full=%d,free=%d\n", ppa.g.blk,
		    victim_line->ipc, victim_line->vpc, conv_ftl->lm.victim_line_cnt,
		    conv_ftl->lm.full_line_cnt, conv_ftl->lm.free_line_cnt);

	conv_ftl->wfc.credits_to_refill = victim_line->ipc;

	/* copy back valid data */
	for (ch = 0; ch < spp->nchs; ch++) {
		for (lun = 0; lun < spp->luns_per_ch; lun++) {
			struct nand_lun *lunp;
			ppa.g.ch = ch;
			ppa.g.lun = lun;
			ppa.g.pl = 0;
			lunp = get_lun(conv_ftl->ssd, &ppa);
			pointer = 0;
			if (victim_line->type == DATA) {
				clean_one_block(conv_ftl, &ppa, valid_lpns, &pointer);

				GC_flush(conv_ftl, valid_lpns, pointer);	
			} else if (victim_line->type == TRANS) {	
				clean_one_trans_block(conv_ftl, &ppa);
			}

			mark_block_free(conv_ftl, &ppa);

			if (conv_ftl->cp.enable_gc_delay) {
				struct nand_cmd gce = {
					.type = GC_IO,
					.cmd = NAND_ERASE,
					.stime = 0,	
					.interleave_pci_dma = false,
					.ppa = &ppa,
				};
	
				ssd_advance_nand(conv_ftl->ssd, &gce);
			}
			lunp->gc_endtime = lunp->next_lun_avail_time;
		}
	}

	/* update line status */
	mark_line_free(conv_ftl, &ppa);
	vfree(valid_lpns);
	return 0;
}

static void foreground_gc(struct conv_ftl *conv_ftl)
{
	if (should_gc_high(conv_ftl)) {
		NVMEV_DEBUG_VERBOSE("should_gc_high passed");
		/* perform GC here until !should_gc(conv_ftl) */
		do_gc(conv_ftl, true);
	}
}

static bool is_same_flash_page(struct conv_ftl *conv_ftl, struct ppa ppa1, struct ppa ppa2)
{
	struct ssdparams *spp = &conv_ftl->ssd->sp;
	uint32_t ppa1_page = ppa1.g.pg / spp->pgs_per_flashpg;
	uint32_t ppa2_page = ppa2.g.pg / spp->pgs_per_flashpg;

	return (ppa1.h.blk_in_ssd == ppa2.h.blk_in_ssd) && (ppa1_page == ppa2_page);
}

static bool conv_read(struct nvmev_ns *ns, struct nvmev_request *req, struct nvmev_result *ret)
{
	struct conv_ftl *conv_ftls = (struct conv_ftl *)ns->ftls;
	struct conv_ftl *conv_ftl = &conv_ftls[0];
	/* spp are shared by all instances*/
	struct ssd *ssd = conv_ftl->ssd;
	struct ssdparams *spp = &ssd->sp;

	struct nvme_command *cmd = req->cmd;
	uint64_t lba = cmd->rw.slba;
	uint64_t nr_lba = (cmd->rw.length + 1);
	uint64_t start_lpn = lba / spp->secs_per_pg;
	uint64_t end_lpn = (lba + nr_lba - 1) / spp->secs_per_pg;
	
	uint64_t lpn;
	uint64_t sublat = 0, maxlat = 0;
	uint64_t nsecs_start = req->nsecs_start;
	uint64_t nsecs_completed, nsecs_latest = nsecs_start;
	uint32_t xfer_size, i, j;

	struct ppa prev_ppa;
	struct nand_cmd srd = {
		.type = USER_IO,
		.cmd = NAND_READ,
		.stime = nsecs_start,
		.interleave_pci_dma = true,
	};

	struct nand_lun *old_lun, *lun;
	uint64_t vppn;
	struct cmt_entry *cmt_ent;
	struct ppa ppa, trueppa;	
	simple_segment lru_en;
	lru_en.len = -1;

	if (end_lpn >= spp->tt_pgs) {
		NVMEV_ERROR("%s: lpn passed FTL range (start_lpn=%lld > tt_pgs=%ld)\n", __func__,
			    start_lpn, spp->tt_pgs);
		return false;
	}

	/* normal IO read path */
	for (lpn = start_lpn; lpn <= end_lpn; lpn++) {
		struct ppa cur_ppa;
		bool find_in_flag;
		uint64_t tvpn;
		int read_cnt;
		
		find_in_flag = false;
		old_lun = NULL;
			
		if(!ssd->start_write) {
			continue;
		}
		
		for (i = 0; i < ssd->sp.buffer_size; i++) {
			if (ssd->buffer_lpns[i] == lpn) {
				nsecs_completed = 0;
				find_in_flag = true;
				break;
			}
		}

		if (find_in_flag) {
			conv_ftl->cp.single_read++;
			nsecs_latest = (nsecs_completed > nsecs_latest) ? nsecs_completed : nsecs_latest;
			continue;
		}

		tvpn = lpn / spp->ents_per_pg;
		cmt_ent = cmt_hit(conv_ftl, tvpn);
		read_cnt = 0;			

		if (cmt_ent) {
			segment_search_simple_segment(&cmt_ent->sm, lpn, &vppn, conv_ftl->lem, &lru_en);
			if(!is_same_segment(&lru_en, &cmt_ent->sm)) 
			{
				cmt_ent->sm.inter = lru_en.inter;
				cmt_ent->sm.k_inter = lru_en.k_inter;
				cmt_ent->sm.k_decimal = lru_en.k_decimal;
				cmt_ent->sm.is_accurate = lru_en.is_accurate;
				cmt_ent->sm.slpa = lru_en.slpa;
				cmt_ent->sm.next = lru_en.next;

				tvpn = lpn / spp->ents_per_pg;
				ppa = get_gtd_ent(conv_ftl, tvpn);
				if (!mapped_ppa(&ppa) || !valid_ppa(conv_ftl, &ppa)) {
					continue;
				}
				translation_page_read(conv_ftl, req, &cur_ppa);
				old_lun = get_lun(ssd, &cur_ppa);
			} 
		} else {
			//read_cnt++;
			//pr_info("lpn : %llu | cmt_ent is null -> read_cnt : %d", lpn, read_cnt+1);
			old_lun = process_translation_page_read(conv_ftl, req, lpn, &vppn);
		}
		//if (vppn == INVALID_VAL) {
		//	nsecs_latest = (nsecs_completed > nsecs_latest) ? nsecs_completed : nsecs_latest;
		//	continue;
		//}
		
		ppa = vppn2ppa(ssd, vppn);
		trueppa = get_maptbl_ent(conv_ftl, lpn);

		if (valid_ppa(conv_ftl, &trueppa) && mapped_ppa(&trueppa)) {
			if (old_lun) {
				uint64_t next_time = old_lun->next_lun_avail_time;
				struct nand_lun *p = get_lun(ssd, &ppa);
				p->next_lun_avail_time = (next_time > p->next_lun_avail_time) ? \
							 next_time : p->next_lun_avail_time;
			}
			conv_ftl->cp.model_try++;
			if (ppa2vppn(ssd, &trueppa) != vppn) {
				read_cnt++;
				//pr_info("lpn : %llu | vppn is invalid -> read_cnt : %d", lpn, read_cnt+1);
				old_lun = get_lun(ssd, &ppa);
				srd.type = USER_IO;
				srd.cmd = NAND_READ;
				srd.stime = req->nsecs_start;
				srd.ppa = &ppa;
				nsecs_completed = ssd_advance_nand(ssd, &srd);
				nsecs_latest = (nsecs_completed > nsecs_latest) ? nsecs_completed : nsecs_latest;
				lun = get_lun(ssd, &trueppa);
				lun->next_lun_avail_time = (old_lun->next_lun_avail_time > lun->next_lun_avail_time) ? old_lun->next_lun_avail_time : lun->next_lun_avail_time;
			} else {
				conv_ftl->cp.model_hit++;
			}

			read_cnt++;
			srd.type = USER_IO;
			srd.cmd = NAND_READ;
			srd.stime = req->nsecs_start;
			srd.ppa = &trueppa;
			nsecs_completed = ssd_advance_nand(ssd, &srd);
			nsecs_latest = (nsecs_completed > nsecs_latest) ? nsecs_completed : nsecs_latest;
		} else {
			nsecs_completed = 0;
			nsecs_latest = (nsecs_completed > nsecs_latest) ? nsecs_completed : nsecs_latest;
		}
		
		switch(read_cnt) {
        	    case 1: conv_ftl->cp.single_read++;break;
        	    case 2: conv_ftl->cp.double_read++;break;
        	    case 3: conv_ftl->cp.triple_read++;break;
        	    default: break;
        	};
		nsecs_latest = (nsecs_completed > nsecs_latest) ? nsecs_completed : nsecs_latest;
	}

#if LEAST_LOG
	NVMEV_INFO("single_read_cnt:	%lld\n", conv_ftl->cp.single_read);
	NVMEV_INFO("double_read_cnt: 	%lld\n", conv_ftl->cp.double_read);
	NVMEV_INFO("triple_read_cnt:	%lld\n", conv_ftl->cp.triple_read);
	NVMEV_INFO("total_read_cnt:	%lld\n", conv_ftl->cp.single_read + conv_ftl->cp.double_read + conv_ftl->cp.triple_read);
	NVMEV_INFO("model_try:		%lld\n", conv_ftl->cp.model_try);
	NVMEV_INFO("model_hit:		%lld\n", conv_ftl->cp.model_hit);
#endif
	ret->nsecs_target = nsecs_latest;
	ret->status = NVME_SC_SUCCESS;
	return true;
}

static bool conv_write(struct nvmev_ns *ns, struct nvmev_request *req, struct nvmev_result *ret)
{
	struct conv_ftl *conv_ftls = (struct conv_ftl *)ns->ftls;
	struct conv_ftl *conv_ftl = &conv_ftls[0];

	/* wbuf and spp are shared by all instances */
	struct ssd *ssd = conv_ftl->ssd;
	struct ssdparams *spp = &conv_ftl->ssd->sp;
	struct buffer *wbuf = conv_ftl->ssd->write_buffer;

	struct nvme_command *cmd = req->cmd;
	struct ppa ppa;
	uint64_t lba = cmd->rw.slba;
	uint64_t nr_lba = (cmd->rw.length + 1);
	uint64_t start_lpn = lba / spp->secs_per_pg;
	uint64_t end_lpn = (lba + nr_lba - 1) / spp->secs_per_pg;

	uint64_t lpn;
	uint64_t curlat = 0, maxlat = 0;

	uint64_t nsecs_latest, nsecs_completed; 
	uint64_t nsecs_xfer_completed;
	uint32_t allocated_buf_size;
	int r, i;
	bool update_in_buffer = false;

	ssd->start_write = true;

	if (end_lpn >= spp->tt_pgs) {
		NVMEV_ERROR("%s: lpn passed FTL range (start_lpn=%lld > tt_pgs=%ld)\n", __func__,
				start_lpn, spp->tt_pgs);
	}

	while (should_gc_high(conv_ftl)) {
		r = do_gc(conv_ftl, true);
		if (r == -1) {
			break;
		}
	}
	for (lpn = start_lpn; lpn <= end_lpn; lpn++) {
		write_cnt++;
		if (conv_ftl->lem->bitmap[lpn] != INVALID_BIT) {
			ppa = get_maptbl_ent(conv_ftl, lpn);
			if (mapped_ppa(&ppa)) {
				mark_page_invalid(conv_ftl, &ppa);
				set_rmap_ent(conv_ftl, INVALID_LPN, &ppa);
				ppa.ppa = UNMAPPED_PPA;
				set_maptbl_ent(conv_ftl, lpn, &ppa);
			}
			conv_ftl->lem->bitmap[lpn] = INVALID_BIT;
		}

		if (write_cnt % 1000000 == 0) {
			compact(ssd, conv_ftl->lem);
		}

		for (i = 0; i < ssd->sp.buffer_size; i++) {
			if (ssd->buffer_lpns[i] == lpn) {
				update_in_buffer = true;
				break;
			}
		}

		if (!update_in_buffer) {
			if (ssd->buffer_pointer == spp->buffer_size - 1) {
				ssd->buffer_lpns[ssd->buffer_pointer++] = lpn;
				nsecs_completed = buffer_flush(conv_ftl, req);
				ssd->buffer_pointer = 0;
			} else {
				ssd->buffer_lpns[ssd->buffer_pointer++] = lpn;
				nsecs_completed = 0;
			}
			nsecs_latest = (nsecs_completed > nsecs_latest) ? nsecs_completed : nsecs_latest;
		}
	}

	ret->nsecs_target = nsecs_latest;
	ret->status = NVME_SC_SUCCESS;
	return true;
}

static void conv_flush(struct nvmev_ns *ns, struct nvmev_request *req, struct nvmev_result *ret)
{
	uint64_t start, latest;
	uint32_t i;
	struct conv_ftl *conv_ftls = (struct conv_ftl *)ns->ftls;

	start = local_clock();
	latest = start;
	for (i = 0; i < ns->nr_parts; i++) {
		latest = max(latest, ssd_next_idle_time(conv_ftls[i].ssd));
	}

	NVMEV_DEBUG_VERBOSE("%s: latency=%llu\n", __func__, latest - start);

	ret->status = NVME_SC_SUCCESS;
	ret->nsecs_target = latest;
	return;
}

bool conv_proc_nvme_io_cmd(struct nvmev_ns *ns, struct nvmev_request *req, struct nvmev_result *ret)
{
	struct nvme_command *cmd = req->cmd;
	if (!ns || !req || !req->cmd || !ret) {
		pr_err("conv_proc_nvme_io_cmd: NULL pointer detected (ns=%p, req=%p, cmd=%p, ret=%p)\n",
				ns, req, req ? req->cmd : NULL, ret);
		return false;
	}

	NVMEV_ASSERT(ns->csi == NVME_CSI_NVM);

//	pr_err("conv_proc_nvme_io_cmd: req=%p, cmd=%p, opcode=0x%x\n", req, cmd, cmd ? cmd->common.opcode : -1);

	switch (cmd->common.opcode) {
	case nvme_cmd_write:
		if (!conv_write(ns, req, ret))
			return false;
		break;
	case nvme_cmd_read:
		if (!conv_read(ns, req, ret))
			return false;
		break;
	case nvme_cmd_flush:
		conv_flush(ns, req, ret);
		break;
	default:
		NVMEV_ERROR("%s: command not implemented: %s (0x%x)\n", __func__,
				nvme_opcode_string(cmd->common.opcode), cmd->common.opcode);
		break;
	}

	return true;
}
