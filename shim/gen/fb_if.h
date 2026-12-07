/*
 * This file is @generated automatically.
 * Do not modify anything in here by hand.
 *
 * Created from source file
 *   fb_if.m
 * with
 *   makeobjops.awk
 *
 * See the source file for legal information
 */


#ifndef _fb_if_h_
#define _fb_if_h_

/** @brief Unique descriptor for the FB_GETINFO() method */
extern struct kobjop_desc fb_getinfo_desc;
/** @brief A function implementing the FB_GETINFO() method */
typedef struct fb_info * fb_getinfo_t(device_t dev);

static __inline struct fb_info *
FB_GETINFO(device_t dev)
{
	fb_getinfo_t *_m;
	struct fb_info * rc;
	_m = KOBJOPLOOKUP(((kobj_t)dev), fb_getinfo);
	rc = (*_m)(dev);
	return (rc);
}

#endif /* _fb_if_h_ */
