608,609c608
< 	cmt_entry->sm.offset_info_cnt = sm.offset_info_cnt;
< 	memcpy(cmt_entry->sm.offset_info, sm.offset_info, sizeof(struct offset_info) * MAX_OFFSET_INFO_CNT);
---
> 
962,981d960
< static inline uint16_t find_cum_offset(struct offset_info *cp, int n, uint32_t lpn)
< {
<     int lo = 0, hi = n - 1;
<     uint16_t result = 0;  // default: offset 0
< 
<     if (n > 0) {
<     	while (lo <= hi) {
<     	    int mid = (lo + hi) >> 1;
< 
<     	    if (cp[mid].start_lba <= lpn) {
<     	        result = cp[mid].cum_offset;
<     	        lo = mid + 1;
<     	    } else {
<     	        hi = mid - 1;
<     	    }
<     	}
<     }
<     return result;
< }
< 
991d969
< 	uint16_t cum_offset;
995,999c973,974
< #if LEAST_ENABLE
< 		cum_offset = find_cum_offset(sg->offset_info,
<                                  sg->offset_info_cnt,
<                                  lpns[i]);
< 		off_y[i] = ppns[i]-start_ppn-cum_offset;
---
> #if LEAST_ENABLE	
> 		off_y[i] = ppns[i]-start_ppn-lm->bitmap[lpns[i]];
1051c1026
< 	uint16_t cum_offset;
---
> 
1054,1055c1029
<                 cum_offset = find_cum_offset(sg->offset_info, sg->offset_info_cnt, lpn);
< 		*ppn = (off_lpn * sg->k_inter) + ((off_lpn * sg->k_decimal) / SCALE) + sg->inter + cum_offset;
---
> 		*ppn = (off_lpn * sg->k_inter) + ((off_lpn * sg->k_decimal) / SCALE) + sg->inter + lm->bitmap[lpn];
1066,1067d1039
< 		lru_en->offset_info_cnt = sg->offset_info_cnt;
< 		memcpy(lru_en->offset_info, sg->offset_info, sizeof(struct offset_info) * MAX_OFFSET_INFO_CNT);	
1086,1087c1058
< 			cum_offset = find_cum_offset(sg->offset_info, sg->offset_info_cnt, lpn);
< 			*ppn = (crb_sm->k_inter * off_lpn) + ((crb_sm->k_decimal * off_lpn) / SCALE) + crb_sm->inter + cum_offset;
---
> 			*ppn = (crb_sm->k_inter * off_lpn) + ((crb_sm->k_decimal * off_lpn) / SCALE) + crb_sm->inter + lm->bitmap[lpn];
1184c1155
< static int level_seg_mgmt_insert(simple_segment *new_sim_seg, level_seg_mgmt *lsegm, uint64_t *lpns, uint64_t *ppns, int len, segment_param *sp, learned_mgmt *lm)
---
> static int level_seg_mgmt_insert(level_seg_mgmt *lsegm, uint64_t *lpns, uint64_t *ppns, int len, segment_param *sp, learned_mgmt *lm)
1188c1159
< 	//simple_segment *new_sim_seg;
---
> 	simple_segment *new_sim_seg;
1197c1168
< //	new_sim_seg = vmalloc(sizeof(simple_segment));
---
> 	new_sim_seg = vmalloc(sizeof(simple_segment));
1233c1204
< static void all_seg_mgmt_insert_mappings(simple_segment *new_sim_seg, all_seg_mgmt *all_segs, segment_param *sp, uint64_t *lpns, uint64_t *ppns, int len, learned_mgmt *lm)
---
> static void all_seg_mgmt_insert_mappings(all_seg_mgmt *all_segs, segment_param *sp, uint64_t *lpns, uint64_t *ppns, int len, learned_mgmt *lm)
1235c1206
< 	level_seg_mgmt_insert(new_sim_seg, all_segs->levels, lpns, ppns, len, sp, lm);
---
> 	level_seg_mgmt_insert(all_segs->levels, lpns, ppns, len, sp, lm);
1332c1303
< 	memset(lm->bitmap, 0, sizeof(uint16_t) * conv_ftl->ssd->sp.tt_pgs);
---
> 	memset(lm->bitmap, INVALID_BIT, sizeof(uint16_t) * conv_ftl->ssd->sp.tt_pgs);
1337c1308
< static void flush_lpn_ppn_mappings(simple_segment *new_sim_seg, learned_mgmt *lm, uint64_t *lpns, uint64_t *ppns, int len)
---
> static void flush_lpn_ppn_mappings(learned_mgmt *lm, uint64_t *lpns, uint64_t *ppns, int len)
1339c1310
< 	all_seg_mgmt_insert_mappings(new_sim_seg, lm->all_segs, lm->sp, lpns, ppns, len, lm);
---
> 	all_seg_mgmt_insert_mappings(lm->all_segs, lm->sp, lpns, ppns, len, lm);
1438c1409
< 		lm->bitmap[lpns[i]] = 1;
---
> 		lm->bitmap[lpns[i]] = 0;
1444d1414
< 					simple_segment *new_sim_seg;
1451c1421
< 					flush_lpn_ppn_mappings(new_sim_seg, lm, new_lpn, new_ppn, len);
---
> 					flush_lpn_ppn_mappings(lm, new_lpn, new_ppn, len);
1547c1517
< 		lm->bitmap[lpns[i]] = 1;
---
> 		lm->bitmap[lpns[i]] = 0;
1564,1566d1533
< 					simple_segment *new_sim_seg = vmalloc(sizeof(simple_segment));
< 					new_sim_seg->offset_info_cnt = 0;
< //					new_sim_seg->offset_info = kmalloc(sizeof(struct offset_info) * TRAIN_LEN, GFP_KERNEL);
1572,1576c1539
< 							if (new_sim_seg->offset_info_cnt > 0) {
< 								temp_dummy_length = new_sim_seg->offset_info[new_sim_seg->offset_info_cnt - 1].cum_offset;
< 							} else {
< 								temp_dummy_length = 0;
< 							}
---
> 							temp_dummy_length = lm->bitmap[new_lpn[l - 1]];
1585,1589c1548,1549
< 										if (l - temp_offset > 1) {	
< 											flush_lpn_ppn_mappings(new_sim_seg, lm, new_lpn + temp_offset, new_ppn + temp_offset, l - temp_offset + 1);
< 											new_sim_seg = vmalloc(sizeof(simple_segment));
< 											new_sim_seg->offset_info_cnt = 0;
< //											new_sim_seg->offset_info = kmalloc(sizeof(struct offset_info) * TRAIN_LEN, GFP_KERNEL);
---
> 										if (l - temp_offset > 1) {
> 											flush_lpn_ppn_mappings(lm, new_lpn + temp_offset, new_ppn + temp_offset, l - temp_offset);
1593,1596d1552
< 									} else {
< 										new_sim_seg->offset_info[new_sim_seg->offset_info_cnt].start_lba = new_lpn[l];
< 										new_sim_seg->offset_info[new_sim_seg->offset_info_cnt].cum_offset = temp_dummy_length;
< 										new_sim_seg->offset_info_cnt++;
1598a1555
> 										lm->bitmap[new_lpn[l]] = temp_dummy_length;
1605,1610d1561
< 									if (new_sim_seg->offset_info_cnt >= MAX_OFFSET_INFO_CNT) {	
< 											flush_lpn_ppn_mappings(new_sim_seg, lm, new_lpn + temp_offset, new_ppn + temp_offset, l - temp_offset + 1);
< 											new_sim_seg = vmalloc(sizeof(simple_segment));
< 											new_sim_seg->offset_info_cnt = 0;
< 											temp_offset = l + 1;
< 									}
1620c1571
< 						flush_lpn_ppn_mappings(new_sim_seg, lm, new_lpn + temp_offset, new_ppn + temp_offset, len - temp_offset);
---
> 						flush_lpn_ppn_mappings(lm, new_lpn + temp_offset, new_ppn + temp_offset, len - temp_offset);
