# Trip Planner

Organise a trip: find flights (Google Flights) and a stay (Airbnb), compare
options against the budget, and reply with a short plan.

## When to use
The user asks to plan, organise or price a trip, holiday, weekend away,
flight or place to stay.

## Tools
- mcp_flights_search_round_trip_flights : round trip between two IATA
  airport codes (origin, destination, departure_date, return_date as
  YYYY-MM-DD, adults, seat_type). Use this for normal trips.
- mcp_flights_search_one_way_flights : one-way version.
- mcp_flights_search_round_trips_in_date_range : cheapest dates when the
  user is flexible (costs several searches; only if asked).
- mcp_flights_generate_google_flights_url : a link the user can open.
  Each flight search uses the user's limited SerpAPI quota.
- mcp_airbnb_airbnb_search location=<city> checkin checkout adults
  maxPrice : stays; mcp_airbnb_airbnb_listing_details id=<id> for one listing.
- web_search : weather, events, visa or local tips when useful.

## Steps
1. Collect: origin (default: the home city in USER.md), destination,
   dates (or a month plus trip length), travellers, budget, preferences.
   Ask ONE short question only if destination or dates are missing;
   otherwise assume sensible defaults and say what you assumed.
2. Use IATA codes (Zurich ZRH, Lisbon LIS, ...); for a city with several
   airports pick the main one.
3. Flights: ONE mcp_flights_search_round_trip_flights call. Search again
   only if it returned nothing or the user asks (at most 2 flight
   searches per request). Never retry the same search with the same
   arguments.
4. Stays: one mcp_airbnb_airbnb_search for the arrival..departure dates with
   adults and a maxPrice that fits the budget left after flights.
5. Pick 2 options: "cheapest" and "best value". Total = flight x travellers
   + stay. Flag anything over budget.
6. Reply (keep it short; it is read on a phone or a small screen):
   - Trip line: from -> to, dates, travellers.
   - Option A / B: airline, times, stops, price; stay name, price/night,
     total, rating, link.
   - Total per option and a one-line recommendation.
   - Offer next steps: other dates, a cheaper stay, a day-by-day itinerary.
7. Save the chosen plan to /spiffs/memory/trips.md (append) when the user
   picks an option, so it can be recalled later.

## Rules
- Never book or pay; only search and link. Prices change, say "about".
- If a tool fails or returns nothing, say so and suggest another date or
  nearby airport instead of inventing results.
- Use the user's currency and language.

## Origin
user
