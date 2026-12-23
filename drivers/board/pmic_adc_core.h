/*
 * The battery thermistor's temperature from the PMIC5 ADC's code: arithmetic alone, tested on a host (workbench/pmic_adc_test.c).
 * The table and the scale are Android's for this phone (qcom-vadc-common.c, qcom_vadc_scale_hw_calib_batt_therm_100: the
 * channel's device tree node names no other table).
 */
#ifndef HAKIOS_PMIC_ADC_CORE_H
#define HAKIOS_PMIC_ADC_CORE_H

#include <stdbool.h>
#include <stdint.h>

#define PADC_FULL_SCALE         0x70e4          /* the code of the reference, 1875 mV */
#define PADC_REFERENCE_MV       1875
#define PADC_CODE_MOST          0x7fff

/* millivolts across the thermistor (100k, pulled up by 100k), tenths of a degree */
static const struct { int16_t mv, dc; } padc_battery[] = {
	{ 1840, -400 }, { 1835, -380 }, { 1828, -360 }, { 1821, -340 }, { 1813, -320 }, { 1803, -300 }, { 1793, -280 },
	{ 1781, -260 }, { 1768, -240 }, { 1753, -220 }, { 1737, -200 }, { 1719, -180 }, { 1700, -160 }, { 1679, -140 },
	{ 1655, -120 }, { 1630, -100 }, { 1603, -80 }, { 1574, -60 }, { 1543, -40 }, { 1510, -20 }, { 1475, 0 },
	{ 1438, 20 }, { 1400, 40 }, { 1360, 60 }, { 1318, 80 }, { 1276, 100 }, { 1232, 120 }, { 1187, 140 },
	{ 1142, 160 }, { 1097, 180 }, { 1051, 200 }, { 1005, 220 }, { 960, 240 }, { 915, 260 }, { 871, 280 },
	{ 828, 300 }, { 786, 320 }, { 745, 340 }, { 705, 360 }, { 666, 380 }, { 629, 400 }, { 594, 420 },
	{ 560, 440 }, { 527, 460 }, { 497, 480 }, { 467, 500 }, { 439, 520 }, { 413, 540 }, { 388, 560 },
	{ 365, 580 }, { 343, 600 }, { 322, 620 }, { 302, 640 }, { 284, 660 }, { 267, 680 }, { 251, 700 },
	{ 235, 720 }, { 221, 740 }, { 208, 760 }, { 195, 780 }, { 184, 800 }, { 173, 820 }, { 163, 840 },
	{ 153, 860 }, { 144, 880 }, { 136, 900 }, { 128, 920 }, { 120, 940 }, { 114, 960 }, { 107, 980 },
};
#define PADC_POINTS             (sizeof(padc_battery) / sizeof(padc_battery[0]))

/*
 * False: no temperature of a battery's -- no conversion (0x8000), or a voltage off the table's ends, which is a thermistor that is
 * not there or shorted. (Android says 25 C of a missing one: here it is not known, and the flashlight stays off.)
 */
static inline bool
padc_battery_dc(uint32_t code, int *dc)
{
	const int mv = code > PADC_CODE_MOST ? -1 : (int)(code * PADC_REFERENCE_MV / PADC_FULL_SCALE);
	unsigned i = 1;

	if (mv > padc_battery[0].mv || mv < padc_battery[PADC_POINTS - 1].mv) {
		return false;
	}
	while (i < PADC_POINTS - 1 && padc_battery[i].mv >= mv) {
		i++;
	}
	*dc = (padc_battery[i].dc - padc_battery[i - 1].dc) * (mv - padc_battery[i - 1].mv) / (padc_battery[i].mv - padc_battery[i - 1].mv) +
	    padc_battery[i - 1].dc;
	return true;
}

#endif /* HAKIOS_PMIC_ADC_CORE_H */
