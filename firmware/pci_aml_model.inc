/**
 * The PCI critical section and AML for the host tests of bus/pci.
 *
 * AML runs on its own thread and may access configuration space whenever the
 * PCI code does not hold the critical section. The model makes that happen
 * before every access that is done without the section, and right before the
 * section is entered: AML looks at the whole configuration space, and then flips
 * the SERR bit in the command register of every function.
 *
 * Checked by the model:
 *   A register is only written while the section is held.
 *   AML never sees a register that the PCI code has not finished changing.
 *   No change of AML is lost, which happens when the PCI code reads a register,
 *   AML changes it, and the PCI code writes back what it read.
 *   The section is never entered twice, and never held when a test ends.
 *
 * The test calls __AmlCheckWrite before a write and __AmlAccess before any
 * access. It calls __AmlCheckEnd when a case ends, which __AmlStop does as well.
 * It defines CHECK, and:
 *   PCI_AML_CONFIG   the array that holds configuration space.
 *   __AmlCommand     the command register of a function as two bytes, or NULL
 *                    after the last one.
 */

#define PCI_AML_BIT 0x01 // SERR is bit 8 of the command register, so bit 0 of its high byte.

static uint8_t* __AmlCommand(_In_ unsigned int index);

static uint8_t      g_amlSnapshot[sizeof(PCI_AML_CONFIG)];
static unsigned int g_pciSectionDepth;
static unsigned int g_pciSections;
static int          g_amlStarted;
static uint8_t      g_amlValue;
static unsigned int g_amlRuns;

// Lets AML run from now on. Call it once configuration space is set up.
static void
__AmlStart(void)
{
    CHECK(g_pciSectionDepth == 0);
    for (unsigned int i = 0; __AmlCommand(i) != NULL; i++) {
        __AmlCommand(i)[1] &= (uint8_t)~PCI_AML_BIT;
    }
    memcpy(g_amlSnapshot, PCI_AML_CONFIG, sizeof(PCI_AML_CONFIG));
    g_amlValue = 0;
    g_amlRuns = 0;
    g_pciSections = 0;
    g_amlStarted = 1;
}

static void
__AmlAccess(void)
{
    if (!g_amlStarted || g_pciSectionDepth != 0) {
        return;
    }

    for (unsigned int i = 0; __AmlCommand(i) != NULL; i++) {
        CHECK((__AmlCommand(i)[1] & PCI_AML_BIT) == g_amlValue);
    }
    CHECK(memcmp(g_amlSnapshot, PCI_AML_CONFIG, sizeof(PCI_AML_CONFIG)) == 0);

    g_amlValue ^= PCI_AML_BIT;
    for (unsigned int i = 0; __AmlCommand(i) != NULL; i++) {
        __AmlCommand(i)[1] ^= PCI_AML_BIT;
    }
    memcpy(g_amlSnapshot, PCI_AML_CONFIG, sizeof(PCI_AML_CONFIG));
    g_amlRuns++;
}

// A section that is still held here would keep AML out for ever.
static void
__AmlCheckEnd(void)
{
    CHECK(g_pciSectionDepth == 0);
}

// Ends the model and puts the bit of AML back to 0.
static void
__AmlStop(void)
{
    __AmlCheckEnd();
    __AmlAccess();
    if (g_amlValue != 0) {
        __AmlAccess();
    }
    CHECK(g_amlRuns != 0);
    g_amlStarted = 0;
}

static void
__AmlCheckWrite(void)
{
    CHECK(g_pciSectionDepth == 1);
}

void
PciCriticalSectionEnter(void)
{
    CHECK(g_pciSectionDepth == 0);
    // The last chance of AML before the section.
    __AmlAccess();
    g_pciSectionDepth++;
    g_pciSections++;
}

void
PciCriticalSectionLeave(void)
{
    CHECK(g_pciSectionDepth == 1);
    g_pciSectionDepth--;
    memcpy(g_amlSnapshot, PCI_AML_CONFIG, sizeof(PCI_AML_CONFIG));
}
