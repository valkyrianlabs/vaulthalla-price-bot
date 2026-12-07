---
title: Pricing
description: R2 pricing for storage, Class A and Class B operations, and free tier details.
---

<!-- Excerpt of https://developers.cloudflare.com/r2/platform/pricing/ as served (text/markdown) on 2026-12-07. -->

# Pricing

R2 charges based on the total volume of data stored, along with two classes of operations on that data:

1. [Class A operations](#class-a-operations) which are more expensive and tend to mutate state.
2. [Class B operations](#class-b-operations) which tend to read existing state.

For the Infrequent Access storage class, [data retrieval](#data-retrieval) fees apply. There are no charges for egress bandwidth for any storage class.

## R2 pricing

|  | Standard storage | Infrequent Access storage |
| --- | --- | --- |
| Storage | $0.015 / GB-month | $0.01 / GB-month |
| Class A Operations | $4.50 / million requests | $9.00 / million requests |
| Class B Operations | $0.36 / million requests | $0.90 / million requests |
| Data Retrieval (processing) | None | $0.01 / GB |
| Egress (data transfer to Internet) | Free <sup>[1](#user-content-fn-1)</sup> | Free <sup>[1](#user-content-fn-1)</sup> |
| Buckets per account | First 100,000 included + $0.10 per additional bucket per month | First 100,000 included + $0.10 per additional bucket per month |

### Free tier

|  | Free |
| --- | --- |
| Storage | 10 GB-month / month |
| Class A Operations | 1 million requests / month |
| Class B Operations | 10 million requests / month |
| Egress (data transfer to Internet) | Free <sup>[1](#user-content-fn-1)</sup> |

### Free operations

Free operations include `DeleteObject`, `DeleteBucket` and `AbortMultipartUpload`.
