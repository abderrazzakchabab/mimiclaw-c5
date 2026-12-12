# Trip Planner

Organise a trip: find flights (Google Flights) and a stay (Airbnb), compare
options against the budget, and reply with a short plan.

## When to use
The user asks to plan, organise or price a trip, holiday, weekend away,
flight or place to stay.

## Tools
- mcp_flights_find_airports query=<city> : IATA codes for a city.
- mcp_flights_get_cheapest_flights / mcp_flights_get_best_flights /
  mcp_flights_search_flights : flights between two IATA codes on a date
  (YYYY-MM-DD); give return_date for round trips, adults, seat class.
- mcp_airbnb_airbnb_search location=<city> checkin checkout adults
  maxPrice : stays; mcp_airbnb_airbnb_listing_details id=<id> for one listing.
- web_search : weather, events, visa or local tips when useful.

## Steps
1. Collect: origin (default: the home city in USER.md), destination,
   dates (or a month plus trip length), travellers, budget, preferences.
   Ask ONE short question only if destination or dates are missing;
   otherwise assume sensible defaults and say what you assumed.
2. Resolve airports with mcp_flights_find_airports if you are unsure of codes.
3. Flights: call get_cheapest_flights, and get_best_flights if budget
   allows. If the user is flexible, try +/-1 day on the cheaper side only
   (at most 3 flight searches in total).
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
