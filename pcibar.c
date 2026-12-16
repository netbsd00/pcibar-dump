#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64
#include <ncurses.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <setjmp.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef PCI_ROOT
#define PCI_ROOT "/sys/bus/pci/devices"
#endif
#ifndef PCI_IDS_PATH
#define PCI_IDS_PATH "/usr/share/misc/pci.ids"
#endif
#define MAX_DUMP (1024 * 1024)
#define BAR_COUNT 6
#define IORESOURCE_IO 0x100
#define IORESOURCE_MEM 0x200
#define IORESOURCE_DISABLED 0x10000000
#define IORESOURCE_UNSET 0x20000000

struct bar {
    uint64_t start, size;
    bool memory;
};

static sigjmp_buf bus_fault;
static volatile sig_atomic_t interrupted;

struct settings {
    char bdf[13], offset[32], length[32], interval[32], count[32], output[256];
    int bar;
    unsigned width;
    bool repeat, color, text_output, skip_driver_prompt;
};

static void handle_interrupt(int signal_number)
{
    (void)signal_number;
    interrupted = 1;
}

static void handle_bus_fault(int signal_number)
{
    (void)signal_number;
    siglongjmp(bus_fault, 1);
}

static bool sample(const volatile unsigned char *address, unsigned char *data,
                   size_t length, unsigned width)
{
    struct sigaction action = { .sa_handler = handle_bus_fault }, previous;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGBUS, NULL, &previous) < 0)
        return false;
    if (sigsetjmp(bus_fault, 1)) {
        sigaction(SIGBUS, &previous, NULL);
        return false;
    }
    if (sigaction(SIGBUS, &action, NULL) < 0)
        return false;
    for (size_t i = 0; i < length; i += width) {
        switch (width) {
        case 1:
            data[i] = address[i];
            break;
        case 2: {
            uint16_t value = *(const volatile uint16_t *)(address + i);
            memcpy(data + i, &value, sizeof value);
            break;
        }
        case 4: {
            uint32_t value = *(const volatile uint32_t *)(address + i);
            memcpy(data + i, &value, sizeof value);
            break;
        }
        }
    }
    sigaction(SIGBUS, &previous, NULL);
    return true;
}

static bool store_value(volatile unsigned char *address, unsigned width, uint32_t value)
{
    struct sigaction action = { .sa_handler = handle_bus_fault }, previous;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGBUS, NULL, &previous) < 0)
        return false;
    if (sigsetjmp(bus_fault, 1)) {
        sigaction(SIGBUS, &previous, NULL);
        return false;
    }
    if (sigaction(SIGBUS, &action, NULL) < 0)
        return false;
    switch (width) {
    case 1: *address = (uint8_t)value; break;
    case 2: *(volatile uint16_t *)address = (uint16_t)value; break;
    case 4: *(volatile uint32_t *)address = value; break;
    }
    sigaction(SIGBUS, &previous, NULL);
    return true;
}

static void line(int row, const char *value)
{
    if (row >= 0 && row < LINES)
        mvaddnstr(row, 0, value, COLS - 1);
}

static int menu_at(const char *title, const char *const items[], int count, int selected)
{
    while (!interrupted) {
        int visible = LINES > 3 ? LINES - 3 : 1;
        int first = selected < visible ? 0 : selected - visible + 1;
        erase();
        line(0, title);
        for (int i = first; i < count && i - first < visible; ++i) {
            if (i == selected)
                attron(A_REVERSE);
            line(2 + i - first, items[i]);
            attroff(A_REVERSE);
        }
        line(LINES - 1, "Up/Down: move   Enter: select   Esc: back");
        switch (getch()) {
        case KEY_UP: if (selected > 0) --selected; break;
        case KEY_DOWN: if (selected + 1 < count) ++selected; break;
        case KEY_ENTER: case '\n': return selected;
        case 27: return -1;
        }
    }
    return -1;
}

static int menu(const char *title, const char *const items[], int count)
{
    return menu_at(title, items, count, 0);
}

static bool edit(const char *title, char *value, size_t capacity)
{
    size_t length = strlen(value);
    char *draft = malloc(capacity);
    if (!draft)
        return false;
    memcpy(draft, value, length + 1);
    curs_set(1);
    bool accepted = false;
    while (!interrupted) {
        erase();
        line(0, title);
        size_t visible = COLS > 2 ? (size_t)COLS - 2 : 0;
        line(2, draft + (length > visible ? length - visible : 0));
        line(LINES - 1, "Enter: save   Esc: cancel   Ctrl+U: clear");
        if (LINES > 2)
            move(2, (int)(length > visible ? visible : length));
        int key = getch();
        if (key == 27)
            break;
        if (key == '\n' || key == KEY_ENTER) {
            memcpy(value, draft, length + 1);
            accepted = true;
            break;
        }
        if (key == 21)
            length = 0;
        else if (key == KEY_BACKSPACE || key == 127 || key == 8) {
            if (length)
                --length;
        } else if (key >= 32 && key <= 126 && length + 1 < capacity)
            draft[length++] = (char)key;
        draft[length] = '\0';
    }
    curs_set(0);
    free(draft);
    return accepted;
}

static void message(const char *value)
{
    while (!interrupted) {
        erase();
        line(0, value);
        line(LINES - 1, "Enter or Esc: back");
        int key = getch();
        if (key == '\n' || key == KEY_ENTER || key == 27)
            break;
    }
}

static void read_attribute(const char *bdf, const char *name, char value[16])
{
    char path[256];
    snprintf(path, sizeof path, PCI_ROOT "/%s/%s", bdf, name);
    FILE *file = fopen(path, "r");
    strcpy(value, "?");
    if (file) {
        if (fgets(value, 16, file))
            value[strcspn(value, "\n")] = '\0';
        fclose(file);
    }
}

static int pci_entry(const struct dirent *entry)
{
    unsigned domain, bus, device, function;
    int used = 0;
    return strlen(entry->d_name) == 12 &&
           strspn(entry->d_name, "0123456789abcdefABCDEF:.") == 12 &&
           sscanf(entry->d_name, "%4x:%2x:%2x.%1x%n", &domain, &bus,
                  &device, &function, &used) == 4 && used == 12;
}

struct device_names {
    char vendor_id[16], device_id[16], vendor[96], device[160];
};

static void lookup_device_names(struct device_names devices[], int count)
{
    const char *paths[] = {
        PCI_IDS_PATH, "/usr/share/hwdata/pci.ids", "/usr/share/pci.ids",
        "/usr/share/pciutils/pci.ids"
    };
    FILE *file = NULL;
    for (size_t i = 0; i < sizeof paths / sizeof paths[0] && !file; ++i)
        file = fopen(paths[i], "r");
    if (!file)
        return;

    char *line = NULL;
    size_t capacity = 0;
    char vendor_id[7] = "";
    while (getline(&line, &capacity, file) >= 0) {
        if (line[0] == 'C' && line[1] == ' ')
            break;
        bool device = line[0] == '\t';
        const char *id = line + device;
        if (strspn(id, "0123456789abcdefABCDEF") != 4 ||
            (id[4] != ' ' && id[4] != '\t'))
            continue;
        char key[7] = "0x";
        for (size_t i = 0; i < 4; ++i)
            key[i + 2] = (char)tolower((unsigned char)id[i]);
        char *name = line + device + 4;
        name += strspn(name, " \t");
        name[strcspn(name, "\r\n")] = '\0';
        if (!device)
            memcpy(vendor_id, key, sizeof vendor_id);
        for (int i = 0; i < count; ++i) {
            if (strcmp(devices[i].vendor_id, vendor_id))
                continue;
            if (!device)
                snprintf(devices[i].vendor, sizeof devices[i].vendor, "%s", name);
            else if (!strcmp(devices[i].device_id, key))
                snprintf(devices[i].device, sizeof devices[i].device, "%s", name);
        }
    }
    free(line);
    fclose(file);
}

static void selected_device_label(const char *bdf, char label[320])
{
    if (!*bdf) {
        strcpy(label, "Device (select)");
        return;
    }
    struct device_names names = {0};
    read_attribute(bdf, "vendor", names.vendor_id);
    read_attribute(bdf, "device", names.device_id);
    lookup_device_names(&names, 1);
    const char *vendor = *names.vendor ? names.vendor : names.vendor_id;
    const char *device = *names.device ? names.device : names.device_id;
    snprintf(label, 320, "Device %s  %s / %s", bdf, vendor, device);
}

static void choose_device(char bdf[13], const char *current_bdf)
{
    struct dirent **entries;
    int count = scandir(PCI_ROOT, &entries, pci_entry, alphasort);
    if (count < 0) {
        message(strerror(errno));
        return;
    }
    if (!count) {
        free(entries);
        message("No PCI devices found.");
        return;
    }
    char (*labels)[320] = calloc((size_t)count, sizeof *labels);
    const char **items = calloc((size_t)count, sizeof *items);
    struct device_names *names = calloc((size_t)count, sizeof *names);
    if (labels && items && names) {
        for (int i = 0; i < count; ++i) {
            read_attribute(entries[i]->d_name, "vendor", names[i].vendor_id);
            read_attribute(entries[i]->d_name, "device", names[i].device_id);
        }
        lookup_device_names(names, count);
        int current = 0;
        for (int i = 0; i < count; ++i) {
            char path[256], driver[128];
            const char *name = entries[i]->d_name;
            if (!strcmp(name, current_bdf))
                current = i;
            snprintf(path, sizeof path, PCI_ROOT "/%.12s/driver", name);
            ssize_t length = readlink(path, driver, sizeof driver - 1);
            const char *driver_name = "(unbound)";
            if (length >= 0) {
                driver[length] = '\0';
                const char *slash = strrchr(driver, '/');
                driver_name = slash ? slash + 1 : driver;
            }
            const char *vendor = *names[i].vendor ? names[i].vendor : names[i].vendor_id;
            const char *device = *names[i].device ? names[i].device : names[i].device_id;
            int vendor_width = COLS < 60 ? 14 : 24;
            snprintf(labels[i], sizeof labels[i], "%.12s  %.*s / %s  [%.40s]",
                     name, vendor_width, vendor, device, driver_name);
            items[i] = labels[i];
        }
        int index = menu_at("Select PCI device", items, count, current);
        if (index >= 0)
            memcpy(bdf, entries[index]->d_name, 13);
    } else {
        message("Unable to allocate the PCI device list.");
    }
    for (int i = 0; i < count; ++i)
        free(entries[i]);
    free(entries);
    free(items);
    free(labels);
    free(names);
}

static bool read_bars(const char *bdf, struct bar bars[BAR_COUNT])
{
    char path[128];
    snprintf(path, sizeof path, PCI_ROOT "/%s/resource", bdf);
    FILE *file = fopen(path, "r");
    if (!file)
        return false;
    for (int i = 0; i < BAR_COUNT; ++i) {
        uint64_t start, end, flags;
        if (fscanf(file, "%" SCNx64 " %" SCNx64 " %" SCNx64,
                   &start, &end, &flags) != 3) {
            fclose(file);
            return false;
        }
        bars[i] = (struct bar){0};
        if (!(flags & (IORESOURCE_MEM | IORESOURCE_IO)) ||
            (flags & (IORESOURCE_UNSET | IORESOURCE_DISABLED)) ||
            end < start || end - start == UINT64_MAX)
            continue;
        bars[i] = (struct bar){start, end - start + 1, (flags & IORESOURCE_MEM) != 0};
    }
    fclose(file);
    return true;
}

static int choose_bar(const char *bdf, int current_bar)
{
    struct bar bars[BAR_COUNT];
    if (!read_bars(bdf, bars)) {
        message("Unable to read PCI BAR metadata.");
        return -1;
    }
    char labels[BAR_COUNT][96];
    const char *items[BAR_COUNT];
    for (int i = 0; i < BAR_COUNT; ++i) {
        items[i] = labels[i];
        if (bars[i].size)
            snprintf(labels[i], sizeof labels[i],
                     "BAR %d  %-8s  base 0x%" PRIx64 "  size 0x%" PRIx64,
                     i, bars[i].memory ? "MMIO" : "I/O port", bars[i].start, bars[i].size);
        else
            snprintf(labels[i], sizeof labels[i], "BAR %d  unavailable", i);
    }
    int index = menu_at("Select BAR (MMIO only for dumps)", items, BAR_COUNT,
                        current_bar >= 0 ? current_bar : 0);
    if (index >= 0 && (!bars[index].size || !bars[index].memory)) {
        message("Select an available MMIO BAR.");
        return -1;
    }
    return index;
}

static bool number(const char *input, int base, uint64_t *value)
{
    char *end;
    if (*input < '0' || *input > '9')
        return false;
    errno = 0;
    uintmax_t parsed = strtoumax(input, &end, base);
    if (errno || *end || parsed > UINT64_MAX)
        return false;
    *value = (uint64_t)parsed;
    return true;
}

static int64_t monotonic_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

enum { FORMAT_SETTING = 9, COLOR_SETTING, DRIVER_PROMPT_SETTING,
       START_READING, EXIT_MENU, SETTING_ITEMS };
enum { COLOR_HEADING = 1, COLOR_OFFSET, COLOR_STATUS, COLOR_CHANGE };
enum { SELECT_LEFT = 0x1000, SELECT_RIGHT, SELECT_UP, SELECT_DOWN };
static bool colors_available;

struct dashboard {
    unsigned char *data, *changed;
    char bdf[13], stamp[32], status[160], output[296], device_label[320];
    int bar, selected;
    unsigned width;
    uint64_t offset, count, limit;
    size_t length, first, cursor;
    struct stat resource;
    bool dump_focus, active, write_ready;
};

struct write_editor {
    char original[9], input[9];
    size_t length, position;
    bool driver_attached;
};

static int setting_columns(void)
{
    if (COLS >= 110)
        return 5;
    if (COLS >= 66)
        return 3;
    return COLS >= 44 ? 2 : 1;
}

static int action_row(void)
{
    int columns = setting_columns();
    return 2 + (START_READING - 1 + columns - 1) / columns;
}

static int dump_header(void)
{
    return action_row() + 2;
}

static size_t bytes_per_row(const struct dashboard *view)
{
    size_t available = COLS > 19 ? (size_t)COLS - 19 : 0;
    size_t bytes = available / (view->width * 2 + 1) * view->width;
    if (bytes > 16)
        return 16;
    return bytes ? bytes : view->width;
}

static size_t dump_page(void)
{
    int rows = LINES - dump_header() - 4;
    return rows > 0 ? (size_t)rows : 1;
}

static int format_dump_row(char buffer[160], const struct dashboard *view,
                           size_t index, size_t stride)
{
    int address_width = snprintf(buffer, 160, "%08" PRIx64 " ", view->offset + index);
    int used = address_width;
    for (size_t j = index; j < view->length && j < index + stride; j += view->width) {
        uint32_t value = view->data[j];
        if (view->width == 2) {
            uint16_t word;
            memcpy(&word, view->data + j, sizeof word);
            value = word;
        } else if (view->width == 4) {
            memcpy(&value, view->data + j, sizeof value);
        }
        used += snprintf(buffer + used, 160 - (size_t)used,
                         " %0*" PRIx32, (int)(view->width * 2), value);
    }
    return address_width;
}

static int byte_column(int address_width, size_t index, unsigned width)
{
    const uint16_t endian_probe = 1;
    size_t within_word = index % width;
    if (*(const unsigned char *)&endian_probe == 1)
        within_word = width - 1 - within_word;
    return address_width + 1 + (int)(index / width * (width * 2 + 1) + within_word * 2);
}

static bool digit_changed(unsigned char difference, int digit)
{
    return (difference & (digit == 0 ? 0xf0 : 0x0f)) != 0;
}

static void display_dashboard(const struct settings *settings, struct dashboard *view,
                              const struct write_editor *editor)
{
    char labels[START_READING][320];
    char buffer[160];
    bool color = settings->color && colors_available;
    erase();
    if (color)
        attron(COLOR_PAIR(COLOR_HEADING) | A_BOLD);
    line(0, "PCI BAR Dump | Settings");
    if (color)
        attroff(COLOR_PAIR(COLOR_HEADING) | A_BOLD);
    if (COLS < 30 || LINES <= dump_header() + 4) {
        line(1, "Enlarge the terminal to show settings and dump.");
        line(LINES - 1, view->active ? "Esc: stop" : "Esc: exit");
        refresh();
        return;
    }
    if (settings->bar >= 0)
        snprintf(labels[1], sizeof labels[1], "BAR %d (MMIO)", settings->bar);
    else
        strcpy(labels[1], "BAR (select)");
    snprintf(labels[2], sizeof labels[2], "Offset %s", settings->offset);
    snprintf(labels[3], sizeof labels[3], "Length %s B", settings->length);
    snprintf(labels[4], sizeof labels[4], "Width %u bits", settings->width * 8);
    snprintf(labels[5], sizeof labels[5], "Mode %s", settings->repeat ? "Repeat" : "Once");
    snprintf(labels[6], sizeof labels[6], "Interval %s ms", settings->interval);
    snprintf(labels[7], sizeof labels[7], "Count %s", *settings->count ? settings->count : "Unlimited");
    snprintf(labels[8], sizeof labels[8], "File %s", *settings->output ? settings->output : "(screen only)");
    snprintf(labels[FORMAT_SETTING], sizeof labels[FORMAT_SETTING], "Format %s",
             settings->text_output ? "Text" : "Binary");
    snprintf(labels[COLOR_SETTING], sizeof labels[COLOR_SETTING], "Color %s",
             colors_available ? (settings->color ? "On" : "Off") : "(unavailable)");
    snprintf(labels[DRIVER_PROMPT_SETTING], sizeof labels[DRIVER_PROMPT_SETTING],
             "Driver prompt %s", settings->skip_driver_prompt ? "Off" : "On");
    int columns = setting_columns();
    int cell = COLS / columns;
    if (*settings->output && cell > 10 && strlen(settings->output) > (size_t)(cell - 6))
        snprintf(labels[8], sizeof labels[8], "File ...%s",
                 settings->output + strlen(settings->output) - (size_t)(cell - 9));
    if (!view->dump_focus && view->selected == 0)
        attron(A_REVERSE);
    line(1, view->device_label);
    attroff(A_REVERSE);
    for (int i = 1; i < START_READING; ++i) {
        bool selected = !view->dump_focus && i == view->selected;
        if (selected)
            attron(A_REVERSE);
        mvaddnstr(2 + (i - 1) / columns, (i - 1) % columns * cell, labels[i], cell - 1);
        if (selected)
            attroff(A_REVERSE);
    }

    const char *buttons[] = { view->active ? "[ Stop reading ]" : "[ Start reading ]",
                              "[ Exit ]" };
    for (int i = 0; i < (view->active ? 1 : 2); ++i) {
        int column = i * 21;
        if (column >= COLS - 1)
            break;
        int attributes = A_BOLD;
        if (color)
            attributes |= COLOR_PAIR(COLOR_HEADING);
        if (!view->dump_focus && view->selected == START_READING + i)
            attributes |= A_REVERSE;
        attron(attributes);
        mvaddnstr(action_row(), column, buttons[i], COLS - column - 1);
        attroff(attributes);
    }

    int header = dump_header();
    int edit_row = -1, edit_column = 0;
    strcpy(buffer, "Latest dump");
    if (view->data) {
        int used = snprintf(buffer, sizeof buffer, "Latest dump | %s | Sample #%" PRIu64,
                            view->stamp, view->count);
        if (view->limit)
            used += snprintf(buffer + used, sizeof buffer - (size_t)used,
                             " / %" PRIu64, view->limit);
        snprintf(buffer + used, sizeof buffer - (size_t)used, " | %s BAR %d | %u-bit",
                 view->bdf, view->bar, view->width * 8);
    }
    if (color)
        attron(COLOR_PAIR(COLOR_HEADING) | A_BOLD);
    mvhline(header - 1, 0, (chtype)'-', COLS);
    if (view->dump_focus)
        attron(A_REVERSE);
    line(header, buffer);
    if (view->dump_focus)
        attroff(A_REVERSE);
    if (color)
        attroff(COLOR_PAIR(COLOR_HEADING) | A_BOLD);
    if (view->data) {
        size_t stride = bytes_per_row(view);
        size_t rows = (view->length + stride - 1) / stride;
        size_t page = dump_page();
        size_t last = rows > page ? rows - page : 0;
        if (view->first > last)
            view->first = last;
        for (size_t i = 0; i < page && view->first + i < rows; ++i) {
            size_t index = (view->first + i) * stride;
            int address_width = format_dump_row(buffer, view, index, stride);
            int row = header + 1 + (int)i;
            line(row, buffer);
            if (color) {
                attron(COLOR_PAIR(COLOR_OFFSET));
                mvaddnstr(row, 0, buffer, address_width < COLS ? address_width : COLS - 1);
                attroff(COLOR_PAIR(COLOR_OFFSET));
            }
            for (size_t j = index; j < view->length && j < index + stride; ++j) {
                bool selected = j >= view->cursor && j - view->cursor < view->width;
                int column = byte_column(address_width, j - index, view->width);
                for (int digit = 0; digit < 2; ++digit) {
                    bool changed = digit_changed(view->changed[j], digit);
                    if (column + digit < COLS - 1 && (selected || changed)) {
                        int emphasis = selected ? A_REVERSE : 0;
                        if (changed)
                            emphasis |= A_BOLD | (color ? COLOR_PAIR(COLOR_CHANGE) : A_REVERSE);
                        attron(emphasis);
                        mvaddch(row, column + digit, (chtype)buffer[column + digit]);
                        attroff(emphasis);
                    }
                }
            }
            if (editor && view->cursor >= index && view->cursor - index < stride) {
                size_t width = view->width * 2;
                char field[9] = "________";
                memcpy(field, editor->input, editor->length);
                edit_row = row;
                edit_column = address_width + 1 +
                              (int)((view->cursor - index) / view->width * (width + 1));
                attron(A_UNDERLINE);
                mvaddnstr(row, edit_column, field, (int)width);
                attroff(A_UNDERLINE);
            }
        }
    }
    if (view->data) {
        snprintf(buffer, sizeof buffer, "Selected: %s BAR %d + 0x%" PRIx64 " | %u-bit",
                 view->bdf, view->bar, view->offset + view->cursor, view->width * 8);
        line(LINES - 3, buffer);
    }
    if (color)
        attron(COLOR_PAIR(COLOR_STATUS) | A_BOLD);
    const char *name = strrchr(view->output, '/');
    name = name ? name + 1 : view->output;
    if (*name) {
        char status[sizeof view->status + sizeof view->output + 8];
        snprintf(status, sizeof status, "%s | File %s", view->status, name);
        line(LINES - 2, status);
    } else {
        line(LINES - 2, view->status);
    }
    if (color)
        attroff(COLOR_PAIR(COLOR_STATUS) | A_BOLD);
    if (editor) {
        char edit_status[100];
        const char *input = *editor->input ? editor->input : "(empty)";
        snprintf(edit_status, sizeof edit_status, "Last read: 0x%s | New: %s%s",
                 editor->original, *editor->input ? "0x" : "", input);
        move(LINES - 2, 0);
        clrtoeol();
        line(LINES - 2, edit_status);
        move(LINES - 1, 0);
        clrtoeol();
        line(LINES - 1, editor->driver_attached
             ? "Enter: write  Esc: cancel  Driver attached"
             : "Enter: write  Esc: cancel  Ctrl+U: clear");
        if (edit_row >= 0)
            move(edit_row, edit_column + (int)editor->position);
    } else if (view->dump_focus)
        line(LINES - 1, view->active
             ? "Arrows: scroll  Ctrl+arrows/HJKL: select  Esc: stop"
             : "R: refresh  W: write  Tab/F6: settings  Arrows: scroll  Ctrl+arrows/HJKL: select");
    else
        line(LINES - 1, view->active
             ? "Tab/F6: dump  Enter: stop  Esc: stop"
             : "Tab/F6: dump  Arrows: move  Enter: select  Esc: exit");
    refresh();
}

static bool navigate_dashboard(struct dashboard *view, int key)
{
    if (key == '\t' || key == KEY_BTAB || key == KEY_F(6)) {
        view->dump_focus = !view->dump_focus;
        return true;
    }
    if (key == KEY_RESIZE)
        return true;
    if (view->dump_focus) {
        size_t page = dump_page();
        switch (key) {
        case KEY_UP: if (view->first) --view->first; return true;
        case KEY_DOWN: ++view->first; return true;
        case KEY_PPAGE: view->first = view->first > page ? view->first - page : 0; return true;
        case KEY_NPAGE: view->first += page; return true;
        }
        if (!view->data)
            return false;
        size_t stride = bytes_per_row(view);
        size_t last = view->length - view->width;
        size_t next = view->cursor;
        switch (key) {
        case SELECT_LEFT: case 'h': case 'H':
            if (next >= view->width) next -= view->width;
            break;
        case SELECT_RIGHT: case 'l': case 'L':
            if (next < last) next += view->width;
            break;
        case SELECT_UP: case 'k': case 'K':
            if (next >= stride) next -= stride;
            break;
        case SELECT_DOWN: case 'j': case 'J':
            if (next / stride < last / stride)
                next = next + stride <= last ? next + stride : last;
            break;
        default: return false;
        }
        view->cursor = next;
        size_t row = next / stride;
        if (row < view->first)
            view->first = row;
        else if (row - view->first >= page)
            view->first = row - page + 1;
        return true;
    }
    if (!view->active) {
        int next = view->selected;
        switch (key) {
        case KEY_LEFT: --next; break;
        case KEY_RIGHT: ++next; break;
        case KEY_UP:
            if (next >= START_READING) {
                int columns = setting_columns();
                int last_row = 1 + (START_READING - 2) / columns * columns;
                next = next == EXIT_MENU && last_row + 1 < START_READING
                       ? last_row + 1 : last_row;
            } else {
                next = next > setting_columns() ? next - setting_columns() : 0;
            }
            break;
        case KEY_DOWN:
            if (next < START_READING) {
                next = next ? next + setting_columns() : 1;
                if (next >= START_READING)
                    next = START_READING;
            }
            break;
        default: return false;
        }
        if (next >= 0 && next < SETTING_ITEMS)
            view->selected = next;
        return true;
    }
    return false;
}

static unsigned next_output_sequence(const char *requested)
{
    char directory[256] = ".";
    const char *slash = strrchr(requested, '/');
    const char *base = slash ? slash + 1 : requested;
    if (slash) {
        size_t length = slash == requested ? 1 : (size_t)(slash - requested);
        memcpy(directory, requested, length);
        directory[length] = '\0';
    }
    DIR *dir = opendir(directory);
    if (!dir)
        return 1;
    unsigned highest = 0;
    size_t prefix = strlen(base);
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        const char *name = entry->d_name;
        if (strncmp(name, base, prefix) || name[prefix] != '_')
            continue;
        const char *digits = name + prefix + 1;
        size_t length = strspn(digits, "0123456789");
        if (length < 3 || length > 6 || digits[length] != '_')
            continue;
        const char *stamp = digits + length + 1;
        if (strlen(stamp) != 15 || strspn(stamp, "0123456789") != 8 ||
            stamp[8] != '-' || strspn(stamp + 9, "0123456789") != 6)
            continue;
        unsigned sequence = (unsigned)strtoul(digits, NULL, 10);
        if (sequence > highest)
            highest = sequence;
    }
    closedir(dir);
    return highest + 1;
}

static FILE *open_output(const char *requested, char *actual, size_t capacity)
{
    snprintf(actual, capacity, "%s", requested);
    FILE *file = fopen(actual, "wbx");
    if (file || errno != EEXIST)
        return file;

    time_t now = time(NULL);
    struct tm local;
    char stamp[24];
    if (!localtime_r(&now, &local) ||
        !strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &local)) {
        errno = EIO;
        return NULL;
    }
    for (unsigned sequence = next_output_sequence(requested); sequence <= 999999; ++sequence) {
        int length = snprintf(actual, capacity, "%s_%03u_%s", requested, sequence, stamp);
        if (length < 0 || (size_t)length >= capacity) {
            errno = ENAMETOOLONG;
            return NULL;
        }
        file = fopen(actual, "wbx");
        if (file || errno != EEXIST)
            return file;
    }
    errno = EEXIST;
    return NULL;
}

static bool save_sample(FILE *file, const struct dashboard *view, bool text,
                        const char *date)
{
    if (!text)
        return fwrite(view->data, 1, view->length, file) == view->length;

    if (fprintf(file, "%s %s | Sample #%" PRIu64 " | %s BAR %d | %u-bit\n",
                date, view->stamp, view->count, view->bdf, view->bar, view->width * 8) < 0)
        return false;
    char row[160];
    for (size_t i = 0; i < view->length; i += 16) {
        format_dump_row(row, view, i, 16);
        if (fprintf(file, "%s\n", row) < 0)
            return false;
    }
    return fputc('\n', file) != EOF;
}

static bool edit_selected(const struct settings *settings, struct dashboard *view,
                          struct write_editor *editor)
{
    size_t digits = view->width * 2;
    bool accepted = false;
    while (!interrupted) {
        bool visible = COLS >= 30 && LINES > dump_header() + 4;
        curs_set(visible ? 1 : 0);
        if (visible) {
            size_t row = view->cursor / bytes_per_row(view);
            size_t page = dump_page();
            if (row < view->first)
                view->first = row;
            else if (row - view->first >= page)
                view->first = row - page + 1;
        }
        display_dashboard(settings, view, editor);
        int key = getch();
        if (key == 27)
            break;
        if (!visible)
            continue;
        size_t position = editor->position;
        size_t length = editor->length;
        if (key == '\n' || key == KEY_ENTER) {
            if (length) {
                accepted = true;
                break;
            }
        } else if (key == KEY_LEFT && position > 0) {
            --editor->position;
        } else if (key == KEY_RIGHT && position < length) {
            ++editor->position;
        } else if (key == KEY_HOME) {
            editor->position = 0;
        } else if (key == KEY_END) {
            editor->position = length;
        } else if (key == 21) {
            editor->input[0] = '\0';
            editor->position = editor->length = 0;
        } else if ((key == KEY_BACKSPACE || key == 127 || key == 8) && position > 0) {
            memmove(editor->input + position - 1, editor->input + position, length - position + 1);
            --editor->position;
            --editor->length;
        } else if (key >= 0 && key < 128 && isxdigit(key)) {
            if (length < digits) {
                memmove(editor->input + position + 1, editor->input + position, length - position + 1);
                ++editor->length;
            } else if (position == length) {
                continue;
            }
            editor->input[position] = (char)tolower(key);
            ++editor->position;
        }
    }
    curs_set(0);
    return accepted;
}

static void write_selected(const struct settings *settings, struct dashboard *view)
{
    if (!view->write_ready || strcmp(settings->bdf, view->bdf) ||
        settings->bar != view->bar || settings->width != view->width) {
        strcpy(view->status, "Read a fresh dump for the selected device, BAR and width first.");
        return;
    }
    uint64_t offset = view->offset + view->cursor;
    unsigned width = view->width;
    uint32_t old = view->data[view->cursor];
    if (width == 2) {
        uint16_t word;
        memcpy(&word, view->data + view->cursor, sizeof word);
        old = word;
    } else if (width == 4) {
        memcpy(&old, view->data + view->cursor, sizeof old);
    }
    char path[128];
    snprintf(path, sizeof path, PCI_ROOT "/%s/driver", view->bdf);
    struct write_editor editor = {
        .length = width * 2, .position = width * 2, .driver_attached = access(path, F_OK) == 0
    };
    snprintf(editor.original, sizeof editor.original, "%0*" PRIx32, (int)editor.length, old);
    strcpy(editor.input, editor.original);
    if (!edit_selected(settings, view, &editor) || interrupted)
        return;
    uint32_t value = (uint32_t)strtoul(editor.input, NULL, 16);

    struct bar bars[BAR_COUNT];
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0 || offset > INT64_MAX || offset % width ||
        !read_bars(view->bdf, bars) || !bars[view->bar].memory ||
        offset > bars[view->bar].size || width > bars[view->bar].size - offset) {
        strcpy(view->status, "Write target is outside an available MMIO BAR.");
        return;
    }
    snprintf(path, sizeof path, PCI_ROOT "/%s/resource%d", view->bdf, view->bar);
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        snprintf(view->status, sizeof view->status, "Open BAR for write: %s", strerror(errno));
        return;
    }
    struct stat current;
    if (fstat(fd, &current) < 0 || current.st_dev != view->resource.st_dev ||
        current.st_ino != view->resource.st_ino) {
        close(fd);
        view->write_ready = false;
        strcpy(view->status, "BAR resource changed. Read a fresh dump before writing.");
        return;
    }
    size_t delta = (size_t)(offset % (uint64_t)page);
    void *mapping = mmap(NULL, delta + width, PROT_WRITE, MAP_SHARED, fd,
                         (off_t)(offset - delta));
    int map_error = errno;
    close(fd);
    if (mapping == MAP_FAILED) {
        snprintf(view->status, sizeof view->status, "Map BAR for write: %s", strerror(map_error));
        return;
    }
    bool written = !interrupted &&
                   store_value((volatile unsigned char *)mapping + delta, width, value);
    munmap(mapping, delta + width);
    if (written)
        snprintf(view->status, sizeof view->status,
                 "Write issued at 0x%" PRIx64 ". Dump shows last read.", offset);
    else
        strcpy(view->status, "MMIO write failed or was interrupted.");
}

static void dump(const struct settings *settings, struct dashboard *view,
                 uint64_t offset, size_t length, int64_t interval, uint64_t limit,
                 bool refresh_only)
{
    const char *bdf = settings->bdf;
    int bar = settings->bar;
    unsigned width = settings->width;
    const char *output = refresh_only ? "" : settings->output;
    struct bar bars[BAR_COUNT];
    if (!read_bars(bdf, bars) || !bars[bar].memory ||
        offset > bars[bar].size || length > bars[bar].size - offset) {
        strcpy(view->status, "Requested range is outside an available MMIO BAR.");
        return;
    }
    char path[128];
    snprintf(path, sizeof path, PCI_ROOT "/%s/driver", bdf);
    if (!settings->skip_driver_prompt && access(path, F_OK) == 0) {
        const char *items[] = {"Cancel", "Read the requested range"};
        if (menu("Driver attached: MMIO reads can affect device state.", items, 2) != 1)
            return;
    }
    long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0 || offset > INT64_MAX) {
        strcpy(view->status, "Unable to map the requested BAR offset.");
        return;
    }
    size_t delta = (size_t)(offset % (uint64_t)page_size);
    snprintf(path, sizeof path, PCI_ROOT "/%s/resource%d", bdf, bar);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        snprintf(view->status, sizeof view->status, "Open BAR: %s", strerror(errno));
        return;
    }
    struct stat resource;
    bool identified = fstat(fd, &resource) == 0;
    if (refresh_only && view->resource.st_ino &&
        (!identified || resource.st_dev != view->resource.st_dev ||
         resource.st_ino != view->resource.st_ino)) {
        close(fd);
        view->write_ready = false;
        strcpy(view->status, "BAR resource changed. Start a new dump from Settings.");
        return;
    }
    void *mapping = mmap(NULL, delta + length, PROT_READ, MAP_SHARED, fd,
                         (off_t)(offset - delta));
    int map_error = errno;
    close(fd);
    if (mapping == MAP_FAILED) {
        snprintf(view->status, sizeof view->status, "Map BAR: %s", strerror(map_error));
        return;
    }
    unsigned char *snapshot = refresh_only ? NULL : malloc(length);
    unsigned char *changed = refresh_only ? NULL : malloc(length);
    unsigned char *data = malloc(length);
    if (!data || (!refresh_only && (!snapshot || !changed))) {
        free(data);
        free(snapshot);
        free(changed);
        munmap(mapping, delta + length);
        strcpy(view->status, "Unable to allocate dump buffers.");
        return;
    }
    FILE *file = NULL;
    char actual[sizeof settings->output + 40];
    if (!refresh_only)
        view->output[0] = '\0';
    if (*output) {
        file = open_output(output, actual, sizeof actual);
        if (!file) {
            snprintf(view->status, sizeof view->status, "Open output: %s", strerror(errno));
            free(snapshot);
            free(data);
            free(changed);
            munmap(mapping, delta + length);
            return;
        }
        strcpy(view->output, actual);
    }

    uint64_t count = 0;
    int64_t due = monotonic_ms(), next_display = due;
    bool redraw = true;
    view->active = true;
    strcpy(view->status, "Reading...");
    while (!interrupted && view->active) {
        int64_t now = monotonic_ms();
        if (now >= due) {
            if (!sample((const volatile unsigned char *)mapping + delta, data, length, width)) {
                strcpy(view->status, "MMIO read failed. Sampling stopped.");
                break;
            }
            ++count;
            if (count == 1 && !refresh_only) {
                free(view->data);
                free(view->changed);
                view->data = snapshot;
                view->changed = changed;
                snapshot = NULL;
                changed = NULL;
                memset(view->changed, 0, length);
                view->first = 0;
                view->cursor = 0;
                view->write_ready = identified;
                view->resource = identified ? resource : (struct stat){0};
                strcpy(view->bdf, bdf);
                view->bar = bar;
                view->offset = offset;
                view->length = length;
                view->width = width;
                view->limit = limit;
            } else {
                for (size_t i = 0; i < length; ++i)
                    view->changed[i] = data[i] ^ view->data[i];
            }
            memcpy(view->data, data, length);
            if (refresh_only) {
                ++view->count;
                view->limit = 0;
                view->output[0] = '\0';
            } else {
                view->count = count;
            }
            struct timespec wall;
            struct tm local;
            char date[11] = "unknown";
            strcpy(view->stamp, "--:--:--.---");
            if (clock_gettime(CLOCK_REALTIME, &wall) == 0 && localtime_r(&wall.tv_sec, &local)) {
                if (!strftime(date, sizeof date, "%Y-%m-%d", &local))
                    strcpy(date, "unknown");
                strftime(view->stamp, sizeof view->stamp, "%H:%M:%S", &local);
                snprintf(view->stamp + 8, sizeof view->stamp - 8, ".%03ld", wall.tv_nsec / 1000000);
            }
            if (file && (!save_sample(file, view, settings->text_output, date) || fflush(file) == EOF)) {
                strcpy(view->status, "Error writing output file. Sampling stopped.");
                break;
            }
            if (limit && count >= limit) {
                strcpy(view->status, refresh_only ? "Refreshed." : "Complete.");
                break;
            }
            int64_t finished = monotonic_ms();
            due += ((finished - due) / interval + 1) * interval;
            redraw = redraw || now >= next_display;
        }
        if (redraw) {
            display_dashboard(settings, view, NULL);
            next_display = monotonic_ms() + 50;
            redraw = false;
        }
        int64_t delay = due - monotonic_ms();
        timeout(delay <= 0 ? 0 : delay < 100 ? (int)delay : 100);
        int key = getch();
        if (key == 27 || (!view->dump_focus && (key == '\n' || key == KEY_ENTER))) {
            strcpy(view->status, "Stopped.");
            break;
        }
        redraw = navigate_dashboard(view, key);
    }
    view->active = false;
    timeout(100);
    if (file && fclose(file) == EOF)
        strcpy(view->status, "Error closing output file.");
    free(snapshot);
    free(changed);
    free(data);
    munmap(mapping, delta + length);
}

static bool saved_field(FILE *file, char *value, size_t capacity)
{
    char buffer[258];
    if (!fgets(buffer, sizeof buffer, file))
        return false;
    char *newline = strchr(buffer, '\n');
    if (!newline || (size_t)(newline - buffer) >= capacity)
        return false;
    *newline = '\0';
    strcpy(value, buffer);
    return true;
}

static void load_settings(const char *path, struct settings *settings)
{
    FILE *file = fopen(path, "r");
    if (!file)
        return;
    struct settings saved = *settings;
    struct dirent entry = {0};
    char version[16], options[4];
    if (saved_field(file, version, sizeof version) && !strcmp(version, "pcibar 1") &&
        saved_field(file, saved.bdf, sizeof saved.bdf) &&
        saved_field(file, options, sizeof options) && strlen(options) == 3 &&
        options[0] >= '0' && options[0] <= '0' + BAR_COUNT &&
        (options[1] == '1' || options[1] == '2' || options[1] == '4') &&
        (options[2] == '0' || options[2] == '1') &&
        saved_field(file, saved.offset, sizeof saved.offset) &&
        saved_field(file, saved.length, sizeof saved.length) &&
        saved_field(file, saved.interval, sizeof saved.interval) &&
        saved_field(file, saved.count, sizeof saved.count) &&
        saved_field(file, saved.output, sizeof saved.output)) {
        strcpy(entry.d_name, saved.bdf);
        saved.bar = options[0] - '0' - 1;
        saved.width = (unsigned)(options[1] - '0');
        saved.repeat = options[2] == '1';
        char color[2];
        if (saved_field(file, color, sizeof color))
            saved.color = !strcmp(color, "1");
        char format[2];
        if (saved_field(file, format, sizeof format))
            saved.text_output = !strcmp(format, "1");
        char skip_prompt[2];
        if (saved_field(file, skip_prompt, sizeof skip_prompt))
            saved.skip_driver_prompt = !strcmp(skip_prompt, "1");
        if (pci_entry(&entry) || (!*saved.bdf && saved.bar == -1))
            *settings = saved;
    }
    fclose(file);
}

static bool save_settings(const char *path, const struct settings *settings)
{
    size_t size = strlen(path) + sizeof ".XXXXXX";
    char *temporary = malloc(size);
    if (!temporary)
        return false;
    snprintf(temporary, size, "%s.XXXXXX", path);
    int fd = mkstemp(temporary);
    bool success = false;
    if (fd >= 0) {
        FILE *file = fdopen(fd, "w");
        if (file) {
            bool written = fprintf(file, "pcibar 1\n%s\n%d%u%u\n%s\n%s\n%s\n%s\n%s\n%u\n%u\n%u\n",
                                   settings->bdf, settings->bar + 1, settings->width,
                                   (unsigned)settings->repeat, settings->offset,
                                   settings->length, settings->interval,
                                   settings->count, settings->output, (unsigned)settings->color,
                                   (unsigned)settings->text_output,
                                   (unsigned)settings->skip_driver_prompt) >= 0;
            success = fclose(file) == 0 && written && rename(temporary, path) == 0;
        } else {
            close(fd);
        }
        if (!success)
            unlink(temporary);
    }
    free(temporary);
    return success;
}

int main(void)
{
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        fputs("pcibar requires an interactive terminal.\n", stderr);
        return EXIT_FAILURE;
    }
    initscr();
    struct sigaction action = { .sa_handler = handle_interrupt };
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);
    cbreak();
    noecho();
    keypad(stdscr, TRUE);
    define_key("\033[1;5D", SELECT_LEFT);
    define_key("\033[1;5C", SELECT_RIGHT);
    define_key("\033[1;5A", SELECT_UP);
    define_key("\033[1;5B", SELECT_DOWN);
    set_escdelay(25);
    curs_set(0);
    timeout(100);
    if (has_colors() && start_color() == OK && COLORS >= 8 && COLOR_PAIRS > COLOR_CHANGE) {
        short background = use_default_colors() == OK ? -1 : COLOR_BLACK;
        colors_available = init_pair(COLOR_HEADING, COLOR_CYAN, background) == OK &&
                           init_pair(COLOR_OFFSET, COLOR_YELLOW, background) == OK &&
                           init_pair(COLOR_STATUS, COLOR_GREEN, background) == OK &&
                           init_pair(COLOR_CHANGE, COLOR_RED, background) == OK;
    }

    struct settings settings = {
        .offset = "0x0", .length = "0x10", .interval = "250", .bar = -1, .width = 4
    };
    const char *home = getenv("HOME");
    char *config = NULL;
    if (home && *home) {
        size_t size = strlen(home) + sizeof "/.pcibar.conf";
        config = malloc(size);
        if (config) {
            snprintf(config, size, "%s/.pcibar.conf", home);
            load_settings(config, &settings);
        }
    }
    struct dashboard view = { .status = "Ready." };
    selected_device_label(settings.bdf, view.device_label);
    bool done = false;
    bool redraw = true;
    while (!interrupted && !done) {
        if (redraw)
            display_dashboard(&settings, &view, NULL);
        int key = getch();
        if (key == 27)
            break;
        if (view.dump_focus && COLS >= 30 && LINES > dump_header() + 4 &&
            (key == 'w' || key == 'W' || key == 'r' || key == 'R')) {
            if (key == 'w' || key == 'W') {
                write_selected(&settings, &view);
            } else if (!view.data) {
                strcpy(view.status, "Start a dump before refreshing.");
            } else {
                struct settings target = settings;
                strcpy(target.bdf, view.bdf);
                target.bar = view.bar;
                target.width = view.width;
                dump(&target, &view, view.offset, view.length, 0, 1, true);
            }
            redraw = true;
            continue;
        }
        redraw = navigate_dashboard(&view, key);
        if (view.dump_focus || (key != '\n' && key != KEY_ENTER) ||
            COLS < 30 || LINES <= dump_header() + 4)
            continue;
        redraw = true;
        switch (view.selected) {
        case 0: {
            char selected[13] = "";
            choose_device(selected, settings.bdf);
            if (*selected && strcmp(settings.bdf, selected)) {
                strcpy(settings.bdf, selected);
                settings.bar = -1;
                view.write_ready = false;
            }
            if (*selected)
                selected_device_label(settings.bdf, view.device_label);
            break;
        }
        case 1:
            if (!*settings.bdf)
                message("Select a PCI device first.");
            else {
                int selected = choose_bar(settings.bdf, settings.bar);
                if (selected >= 0 && selected != settings.bar) {
                    settings.bar = selected;
                    view.write_ready = false;
                }
            }
            break;
        case 2: edit("Offset in bytes (decimal or 0x hex)", settings.offset, sizeof settings.offset); break;
        case 3: edit("Length in bytes (decimal or 0x hex)", settings.length, sizeof settings.length); break;
        case 4: {
            const char *widths[] = {"8 bits", "16 bits", "32 bits"};
            int current = settings.width == 4 ? 2 : settings.width == 2 ? 1 : 0;
            int selected = menu_at("Select access width", widths, 3, current);
            if (selected >= 0 && (1U << selected) != settings.width) {
                settings.width = 1U << selected;
                view.write_ready = false;
            }
            break;
        }
        case 5: settings.repeat = !settings.repeat; break;
        case 6: edit("Read interval in milliseconds (1 to 2147483647)", settings.interval, sizeof settings.interval); break;
        case 7: edit("Repeat count (blank for unlimited)", settings.count, sizeof settings.count); break;
        case 8: edit("Output file (blank for screen only)", settings.output, sizeof settings.output); break;
        case FORMAT_SETTING:
            settings.text_output = !settings.text_output;
            break;
        case COLOR_SETTING:
            if (colors_available)
                settings.color = !settings.color;
            break;
        case DRIVER_PROMPT_SETTING:
            settings.skip_driver_prompt = !settings.skip_driver_prompt;
            break;
        case START_READING: {
            uint64_t offset, length, interval = 0, count = settings.repeat ? 0 : 1;
            if (settings.bar < 0)
                message("Select a PCI device and BAR first.");
            else if (!number(settings.offset, strncmp(settings.offset, "0x", 2) &&
                                          strncmp(settings.offset, "0X", 2) ? 10 : 16, &offset) ||
                     !number(settings.length, strncmp(settings.length, "0x", 2) &&
                                          strncmp(settings.length, "0X", 2) ? 10 : 16, &length) ||
                     !length || length > MAX_DUMP || offset % settings.width || length % settings.width)
                message("Use aligned offset and length values. Length must be 1 byte to 1 MiB.");
            else if (settings.repeat && (!number(settings.interval, 10, &interval) || !interval || interval > INT32_MAX))
                message("Enter a positive interval in milliseconds (up to 2147483647).");
            else if (settings.repeat && *settings.count && (!number(settings.count, 10, &count) || !count))
                message("Enter a positive repeat count or leave it blank.");
            else
                dump(&settings, &view, offset, (size_t)length, (int64_t)interval, count, false);
            break;
        }
        default:
            done = true;
            break;
        }
    }
    endwin();
    free(view.data);
    free(view.changed);
    bool saved = config && save_settings(config, &settings);
    free(config);
    if (!saved) {
        fputs("pcibar: unable to save settings to $HOME/.pcibar.conf.\n", stderr);
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
