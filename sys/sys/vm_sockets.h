/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * VM sockets (AF_VSOCK): stream sockets between a virtual machine and its
 * host, addressed by a context ID (CID) and a 32-bit port. The names are
 * Linux's (<linux/vm_sockets.h>), so that programs written for it build
 * here; struct sockaddr_vm starts with the BSD length byte.
 */

#ifndef _SYS_VM_SOCKETS_H_
#define	_SYS_VM_SOCKETS_H_

#include <sys/_types.h>

#ifndef _SA_FAMILY_T_DECLARED
typedef	__sa_family_t	sa_family_t;
#define	_SA_FAMILY_T_DECLARED
#endif

/* Any CID or port: bind() to every local CID, or have a port picked. */
#define	VMADDR_CID_ANY		(-1U)
#define	VMADDR_PORT_ANY		(-1U)
/* Well-known CIDs. */
#define	VMADDR_CID_HYPERVISOR	0
#define	VMADDR_CID_LOCAL	1
#define	VMADDR_CID_HOST		2

struct sockaddr_vm {
	__uint8_t	svm_len;	/* sizeof(struct sockaddr_vm) */
	sa_family_t	svm_family;	/* AF_VSOCK */
	__uint16_t	svm_reserved1;
	__uint32_t	svm_port;
	__uint32_t	svm_cid;
	__uint8_t	svm_zero[4];	/* pad to sizeof(struct sockaddr) */
};

#endif /* !_SYS_VM_SOCKETS_H_ */
