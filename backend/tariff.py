"""Egyptian residential tariff (Aug 2026 values). Edit the tables if prices change.

Rules used (see G1 report, Table 1):
  0-50 kWh at 0.68, 51-100 at 0.98 (stepped)
  101-200: whole month at 1.15
  201-350 and 351-650: stepped on top of 200 kWh at 1.15
  651-1000: whole month at 2.41   (inferred from published bills, check on a real bill)
  >1000:    whole month at 2.74
plus a monthly customer-service fee that depends on the tier.
"""
FEES = [3, 6, 12, 20, 50, 60, 100]          # EGP per month, tier 1..7
EDGES = [50, 100, 200, 350, 650, 1000]      # kWh where a new tier starts (above this value)
TIER_NAMES = ["0-50", "51-100", "0-200", "201-350", "351-650", "0-1000", "above 1000"]


def tier(e):
    """Tier index 0..6 for monthly energy e (kWh)."""
    for i, edge in enumerate(EDGES):
        if e <= edge:
            return i
    return 6


def energy_cost(e):
    if e <= 50:   return e * 0.68
    if e <= 100:  return 50 * 0.68 + (e - 50) * 0.98
    if e <= 200:  return e * 1.15
    if e <= 350:  return 200 * 1.15 + (e - 200) * 1.73
    if e <= 650:  return 200 * 1.15 + 150 * 1.73 + (e - 350) * 2.14
    if e <= 1000: return e * 2.41
    return e * 2.74


def bill(e):
    """Total monthly bill in EGP for e kWh (energy + service fee)."""
    e = max(0.0, e)
    return energy_cost(e) + FEES[tier(e)]


def next_edge(e):
    """The next tier boundary above e, or None above 1000 kWh."""
    for edge in EDGES:
        if e <= edge:
            return edge
    return None


def jump_at(edge):
    """Extra EGP caused by the first kWh past this edge."""
    return bill(edge + 1) - bill(edge)


if __name__ == "__main__":          # T5: compare with the regulator's published bills
    for e in [50, 100, 200, 350, 650, 1000, 1001]:
        print(f"{e:5} kWh -> {bill(e):8.2f} EGP")
    for edge in EDGES:
        print(f"crossing {edge}: +{jump_at(edge):.2f} EGP")
