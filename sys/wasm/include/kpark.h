/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 */

#ifndef	_MACHINE_KPARK_H_
#define	_MACHINE_KPARK_H_

/* The calls a park cycle restarts (park.c); <sys/kpark.h> has the rules. */
struct thread;
bool	kpark_restart(struct thread *td);

#define	KPARK_DEADLINE(td, sbtp) do {					\
	if ((td)->td_md.md_parkrestarted)				\
		*(sbtp) = (td)->td_md.md_parkdeadline;			\
	else								\
		(td)->td_md.md_parkdeadline = *(sbtp);			\
} while (0)
#define	KPARK_RESTART(td)	kpark_restart(td)
#define	KPARK_RESTARTED(td)	((td)->td_md.md_parkrestarted != 0)

#endif /* !_MACHINE_KPARK_H_ */
