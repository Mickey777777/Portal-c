#include "campaign.h"
#include "library.h"

#include <stdio.h>

static void chamber_card(LibraryCard *card, int index, const UiList *list, void *data)
{
    const LevelEntry *entries = data;
    const UiItem *item = &list->items[index];
    snprintf(card->status, sizeof card->status, "%s", item->locked ? "Locked" : *item->detail ? "Cleared" : "Available");
    card->label[0] = "PAR";
    card->label[1] = "BEST TIME";
    snprintf(card->value[1], sizeof card->value[1], "%s", *item->detail ? item->detail : "--:--");
    if (library_load_level(card, entries[index].path)) {
        snprintf(card->value[0], sizeof card->value[0], "%d:%02d", card->level.par / 60, card->level.par % 60);
        snprintf(card->note, sizeof card->note, "%s", level_hint(&card->level, input_using_gamepad()));
    }
}

int campaign_select(const LevelEntry *entries, const UiItem *items, int n, int sel, int cleared)
{
    char status[64];
    snprintf(status, sizeof status, "%d/%d cleared", cleared, n);
    UiList list = { .title = "CAMPAIGN", .subtitle = status, .items = items, .n = n, .sel = sel,
                    .footer = "W/S  Move    Enter  Play    Esc  Back",
                    .pad_footer = "D-pad  Move    A  Play    Start  Back" };
    LibraryPage page = { .kind = LIB_CAMPAIGN, .heading = "CHAMBERS", .column = "RECORD", .cleared = cleared,
                         .inspect = chamber_card, .data = (void *)entries };
    return library_select(&list, &page);
}
