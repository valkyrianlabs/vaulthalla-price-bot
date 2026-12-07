---
title: Spaces Pricing
description: Billing and pricing information for DigitalOcean Spaces, including storage and bandwidth costs.
product: Spaces
url: https://docs.digitalocean.com/products/spaces/details/pricing/
last_updated: "2026-11-17"
---

<!-- The page as served (text/markdown) by
     https://docs.digitalocean.com/products/spaces/details/pricing/index.html.md on 2026-12-07, unedited. -->

> **For AI agents:** The documentation index is at [https://docs.digitalocean.com/llms.txt](https://docs.digitalocean.com/llms.txt). Markdown versions of pages use the same URL with `index.html.md` in place of the HTML page (for example, append `index.html.md` to the directory path instead of opening the HTML document).

# Spaces Pricing

Last verified 17 Nov 2026

Spaces Object Storage is an S3-compatible service for storing and serving large amounts of data. The built-in Spaces CDN minimizes page load times, improves performance, and reduces bandwidth and infrastructure costs.

## Subscription

The base price of a Spaces Standard Storage subscription is $5.00 per month. Each subscription allows you to create multiple Spaces buckets.

Billing begins when you create your first bucket and ends when you destroy all your buckets. If you cancel your subscription by deleting all buckets, your bill is prorated hourly.

For Spaces bandwidth billing details, see the [bandwidth billing page](https://docs.digitalocean.com/platform/billing/bandwidth/index.html.md#spaces).

## Spaces Standard Storage

The base subscription includes 250 GiB of storage across all of your buckets.

Additional storage beyond this allotment costs $0.02 per GiB per month.

If you destroy all buckets and cancel your subscription, your bill is prorated hourly.

## Bandwidth

Bandwidth pricing applies to both [Spaces Standard Storage](#standard) and [Spaces Cold Storage](#cold).

Spaces subscriptions include 1,024 GiB of outbound data transfer (from Spaces buckets to the internet), which is shared between all buckets. Additional outbound transfer is $0.01 per GiB. Outbound data transfer is free in the following cases:

- From Spaces in NYC3 to Droplets in NYC1, NYC2, and NYC3
- From Spaces in SGP1 to Droplets in SGP1
- From Spaces in SFO2 to Droplets in SFO1, SFO2, and SFO3
- From Spaces in SFO3 to Droplets in SFO1, SFO2, and SFO3
- From Spaces in AMS3 to Droplets in AMS2 and AMS3
- From Spaces in FRA1 to Droplets in FRA1
- From Spaces in SYD1 to Droplets in SYD1
- From Spaces in BLR1 to Droplets in BLR1
- From Spaces in ATL1 to Droplets in ATL1
- From Spaces in LON1 to Droplets in LON1
- From Spaces in TOR1 to Droplets in TOR1
- From Spaces in RIC1 to Droplets in RIC1
- From Spaces in MKC1 to Droplets in MKC1

### Private Spaces Traffic

Droplets that use the [VPC-local DNS resolver](https://docs.digitalocean.com/products/networking/vpc/how-to/use-local-dns-resolver/index.html.md) can access Spaces buckets over DigitalOcean’s internal network instead of the public internet. When a Droplet resolves a Spaces URL through the VPC-local DNS resolver, the request is routed privately and does not count against your Spaces outbound transfer allowance.

Private Spaces traffic is available in all regions. In the following region groups, a Droplet can also access Spaces buckets in other datacenters within the same group over the internal network (for example, a Droplet in NYC1 accessing a bucket in NYC3):

- **AMS** (AMS2, AMS3)
- **NYC** (NYC1, NYC2, NYC3)
- **SFO** (SFO1, SFO2, SFO3)

Traffic between regions in different groups (for example, from a Droplet in NYC to a Spaces bucket in SFO) uses the public endpoint and is billed at the standard rate.

To use the private network route, your Droplet must be configured to use the [VPC-local DNS resolver](https://docs.digitalocean.com/products/networking/vpc/how-to/use-local-dns-resolver/index.html.md). Droplets that use external DNS resolvers (such as Google or Cloudflare) resolve Spaces URLs to the public endpoint, and standard bandwidth billing applies.

Inbound bandwidth to Spaces never counts against your Spaces transfer allowance.

Droplets have their own transfer allowance, independent of Spaces. Traffic from Droplets to Spaces does not count against your Spaces transfer allowance (because inbound bandwidth to Spaces is free), but does currently count against your Droplets’ outbound transfer allowance.

Invoices include a breakdown of bandwidth usage and cost per Spaces bucket. If you have 100 or more Spaces buckets, you can only view this breakdown in the CSV version of the invoice. To view or download invoices, see our [Invoices billing page](https://docs.digitalocean.com/platform/billing/invoices/index.html.md).

## Content Delivery Network (CDN)

The Spaces [Content Delivery Network (CDN)](https://docs.digitalocean.com/products/spaces/details/features/index.html.md#cdn) is included at no additional cost. The transfer allowance included with your base subscription covers both CDN and origin bandwidth. Transfer between the origin and edge servers is counted as part of your transfer allowance.

**Note**:

  To protect our platform from abuse, we may remove access to Spaces for accounts with unresolved billing issues.

  If you are a new DigitalOcean customer and a payment fails, you may lose access to Spaces while billing remains unresolved. How long that access continues depends on your account, as described in [Late Payments](https://docs.digitalocean.com/platform/billing/late-payments/index.html.md).

## Spaces Cold Storage

Spaces Cold Storage is a low-cost storage class optimized for data that is accessed infrequently and retained for long periods. Pricing reflects the longer minimum retention period requirement and retrieval-based trade-offs.

Cold Storage usage is billed per GiB stored and per GiB retrieved:

- **Storage:** $0.007 per GiB per month.
- **Retrieval:** $0.01 per GiB retrieved.

  Retrieval fees are waived for data retrieved up to your average daily Cold Storage usage for the month.
- **Early Deletion and Update:** Objects deleted or updated before the 30-day minimum retention period are billed for the days remaining in that period. Each early deletion or update records the object’s size multiplied by the remaining days, in GiB-days. The first 250 GiB-days each month are free. The remaining GiB-days are divided by the number of days in the month, with a minimum of 28, and billed at $0.007 per GiB-month.

  For example, deleting 300 GiB of data 20 days before the 30-day minimum results in 6,000 GiB-days of early-deletion usage (300 GiB x 20 days). After the free 250 GiB-days, 5,750 GiB-days remain. In a 30-day month, that is about 191.67 GiB-months (5,750 / 30), which costs about $1.34. Because billing is based on remaining retention time, early-deletion usage can exceed the bucket’s maximum size.

Objects smaller than 128 KiB are billed as 128 KiB. Each read operation incurs a 128 KiB minimum retrieval charge, even for partial or smaller reads. Overwrites count as a delete followed by a recreate.