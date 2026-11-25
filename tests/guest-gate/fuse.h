/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SMOLVM_GATE_POC_FUSE_H
#define SMOLVM_GATE_POC_FUSE_H

int start_fuse_request(void);
int finish_fuse_request(void);
void cleanup_fuse_request(void);

#endif
