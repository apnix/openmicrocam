/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/* The exposure tables: a plain table from the IQ file or API 0x140a / 0x140b, its limits and its APEX form. */
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/math64.h>

#include "ae.h"

static struct isp_apex_exposure apex_row(const struct ae_plain_row *row)
{
	s32 tv = isp_apex_usec_to_tv(row->shutter);
	s32 sensor_sv = isp_apex_gain_to_sv(row->sensor_gain);
	s32 sv = isp_apex_gain_to_sv(row->gain);
	s32 av = isp_apex_aperture(row->aperture);

	return (struct isp_apex_exposure){
		.tv = tv, .sensor_sv = sensor_sv, .digital_sv = sv - sensor_sv, .av = av, .bv = av + tv - sv,
	};
}

static void apex_table(struct ae_apex_table *apex, const struct ae_plain_table *table)
{
	int i;

	apex->rows = table->rows;
	for (i = 0; i < table->rows; i++)
		apex->row[i] = apex_row(&table->row[i]);
	apex->first = apex->row[0];
	apex->last = apex->row[table->rows - 1];
}

/* The table's span, gathered row by row. */
struct table_span {
	u32 f_min, f_max, shutter_min, shutter_max, isp_min, isp_max, gain_min, gain_max;
};

static bool fits_sensor(const struct ae_exposure *exp, const struct table_span *span)
{
	return span->shutter_min >= exp->sensor_shutter_min && span->shutter_max <= exp->sensor_shutter_max &&
		span->gain_min >= exp->sensor_gain_min && span->gain_max <= exp->sensor_gain_max;
}

int ae_set_table(struct isp_ae *ae, struct ae_plain_table *table, bool hdr_short)
{
	struct ae_exposure *exp = hdr_short ? &ae->exp_short : &ae->exp;
	const char *which = hdr_short ? "short" : "long";
	struct table_span span = {
		.f_min = 220, .f_max = 10, .shutter_min = 1000000, .isp_min = 0x40000, .gain_min = 0x40000,
	};
	int i;

	if (!table || table->rows > ARRAY_SIZE(table->row)) {
		printk("ae: %s exposure table missing or longer than %zu rows\n", which, ARRAY_SIZE(table->row));
		return -1;
	}
	for (i = 0; i < table->rows; i++) {
		const struct ae_plain_row *row = &table->row[i];
		u32 isp_gain;
		u64 rest;

		if (!row->sensor_gain || !row->aperture) {
			printk("ae: %s exposure table row %d has no sensor gain or aperture\n", which, i);
			return -1;
		}
		isp_gain = (row->gain << 10) / row->sensor_gain;
		span.f_min = min_t(u32, span.f_min, row->aperture);
		span.f_max = max_t(u32, span.f_max, row->aperture);
		span.shutter_min = min(span.shutter_min, row->shutter);
		span.shutter_max = max(span.shutter_max, row->shutter);
		span.isp_min = min(span.isp_min, isp_gain);
		span.isp_max = max(span.isp_max, isp_gain);
		span.gain_min = min(span.gain_min, row->sensor_gain);
		span.gain_max = max(span.gain_max, row->sensor_gain);
		table->exposure[i] = div64_u64_rem((u64)row->gain * row->shutter << 10, row->aperture * row->aperture, &rest);
		if (ae->debug & AE_DEBUG)
			printk("ae: %s row %d: F%u %u us gain %u sensor %u\n", which, i, row->aperture, row->shutter, row->gain, row->sensor_gain);
	}
	if (span.isp_max > exp->isp_gain_limit) {
		printk("ae: %s exposure table: ISP gain up to %u, held at the limit %u\n", which, span.isp_max, exp->isp_gain_limit);
		span.isp_max = exp->isp_gain_limit;
	}

	table->isp_gain_min = span.isp_min;
	table->gain_min = span.gain_min;
	table->shutter_min = span.shutter_min;
	table->isp_gain_max = span.isp_max;
	table->gain_max = span.gain_max;
	table->shutter_max = span.shutter_max;
	if (!fits_sensor(exp, &span)) {
		printk("ae: %s exposure table outside the sensor: gain %u..%u, %u..%u us\n", which, span.gain_min, span.gain_max, span.shutter_min, span.shutter_max);
		return -1;
	}

	exp->f_number_max = span.f_max;
	exp->f_number_min = span.f_min;
	exp->isp_gain_min = span.isp_min;
	exp->gain_min = span.gain_min;
	exp->shutter_min = span.shutter_min;
	exp->isp_gain_max = span.isp_max;
	exp->gain_max = span.gain_max;
	exp->shutter_max = span.shutter_max;
	if (ae->debug & AE_DEBUG)
		printk("ae: %s table limits F%u..%u, %u..%u us, gain %u..%u, ISP %u..%u\n", which, span.f_min, span.f_max, span.shutter_min, span.shutter_max, span.gain_min, span.gain_max, span.isp_min, span.isp_max);

	if (hdr_short) {
		ae->table_short = *table;
		ae->api.table_short = *table;
	} else {
		ae->table = *table;
		ae->api.table = *table;
	}
	if (table->rows)
		apex_table(hdr_short ? &ae->apex_short : &ae->apex, table);
	else
		printk("ae: %s exposure table is empty\n", which);
	ae->update = 1;
	return 0;
}
