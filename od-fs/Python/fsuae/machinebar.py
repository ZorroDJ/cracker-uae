"""The configuration window's machine bar, along its top: the Amiga model, the model's variant and
the video standard (PAL or NTSC), each under a label. A choice edits the configuration at once. As
the rows (configrows.py), the bar is refreshed after a change of what it shows, and its controls
are disabled while the store refuses their edits. Only fsgui and uae are used here."""

import logging
import os

from fsgui.choice import Choice
from fsgui.font import Font
from fsgui.item import Item, same_items
from fsgui.label import Label
from fsgui.layout import HorizontalLayout, VerticalLayout
from fsgui.segmentedchoice import SegmentedChoice
from fsgui.theme import FlatStyle, ThemeColour
from fsgui.widget import Widget
from uae.config.basemodels import base_models
from uae.config.configuration import Configuration, Edit, EditUnavailable, KeySet
from uae.config.configurationview import ConfigurationView
from uae.config.roms import MODEL_ROMS
from uae.config.settings import (
    VIDEO_STANDARDS,
    UAEOption,
    VideoStandard,
    model_edit,
    option_edit,
)
from uae.config.variants import model_variants

from fsuae.hardware import find_rom

from fsuae.configrows import RowWindow
from fsuae.gui.theme import card_background, flat_outline, fsuae_theme, secondary_text

logger = logging.getLogger(__name__)

# Top, right, bottom and left; the bottom line is below the bottom padding.
PADDING = (12, 16, 12, 16)
COLUMN_GAP = 16
LABEL_GAP = 8

LABEL_FONT = Font("UI", 12, Font.SEMI_BOLD, letter_spacing=0.06)
LABEL_HEIGHT = 16

STYLE = FlatStyle(gradient=True, separator=flat_outline)
MODEL_FONT = Font("UI", 13, Font.SEMI_BOLD)
VARIANT_FONT = Font("UI", 13, Font.SEMI_BOLD)
VIDEO_FONT = Font("UI", 13, Font.SEMI_BOLD)
MODEL_WIDTH = 240
# The narrowest the variant gets before its text is cut short.
VARIANT_MIN_WIDTH = 120
VIDEO_SEGMENT_WIDTH = 72

STANDARD_NAMES = {"pal": "PAL", "ntsc": "NTSC"}


class ColumnLabel(Label):
    """A column's label (also a section's heading): in capitals by its style, so that the text
    translates as written; in the secondary text colour unless another is given."""

    def __init__(self, text: str, text_color: ThemeColour = secondary_text) -> None:
        super().__init__(text, font=LABEL_FONT, text_color=text_color, upper=True)

    def calculate_min_height(self, width: float) -> float:
        return LABEL_HEIGHT


class MachineBar(Widget):
    def __init__(self, config: Configuration, window: RowWindow) -> None:
        super().__init__(padding=PADDING)
        self.config = config
        self.window = window
        self.standard = VideoStandard()
        self.style.background_color = card_background
        with HorizontalLayout(gap=COLUMN_GAP):
            with VerticalLayout(gap=LABEL_GAP):
                ColumnLabel("Amiga model")
                items = [Item(model.name, data=model.id) for model in base_models()]
                self.model_choice = Choice(items, font=MODEL_FONT, controlled=True, style=STYLE)
                self.model_choice.set_min_width(MODEL_WIDTH).fill()
            with VerticalLayout(gap=LABEL_GAP).expand():
                ColumnLabel("Variant")
                self.variant_choice = Choice([], font=VARIANT_FONT, controlled=True, style=STYLE)
                self.variant_choice.set_min_width(VARIANT_MIN_WIDTH).fill()
            with VerticalLayout(gap=LABEL_GAP):
                ColumnLabel("Video")
                items = [Item(STANDARD_NAMES[s], data=s) for s in VIDEO_STANDARDS]
                self.standard_choice = SegmentedChoice(
                    items, font=VIDEO_FONT, controlled=True, style=STYLE
                )
                self.standard_choice.set_min_width(len(items) * VIDEO_SEGMENT_WIDTH)
        self.on(self.model_choice.selected, self._model_selected)
        self.on(self.variant_choice.selected, self._variant_selected)
        self.on(self.standard_choice.selected, self._standard_selected)
        # Through a view, as the rows: what a live session has decides which edits the store takes.
        # A change of the base model is a change of everything, which every subscription hears.
        self._view = ConfigurationView()
        self._view.follow(config)
        # Any edit can change what the bar shows (the model, the variant's Kickstart
        # and memory, the video standard), so follow every change.
        self._subscription = self._view.subscribe(
            KeySet.ALL, lambda _change: self.mark_stale()
        )
        self.mark_stale()

    def controls(self) -> list[Widget]:
        return [self.model_choice, self.variant_choice, self.standard_choice]

    def calculate_min_height(self, width: float) -> float:
        top, right, bottom, left = self.padding
        assert self.layout is not None
        content = self.layout.calculate_min_height(width - left - right)
        return top + content + bottom + 1

    def calculate_min_width(self) -> float:
        top, right, bottom, left = self.padding
        assert self.layout is not None
        return left + self.layout.calculate_min_width() + right

    def layout_children(self) -> None:
        # The bottom line is below the padding.
        super().layout_children()
        if self.layout is not None:
            self.layout.height -= 1
            self.layout.layout_children()

    def on_paint(self) -> None:
        super().on_paint()
        dc = self.create_dc()
        dc.set_pen_colour(fsuae_theme(self.theme).divider)
        dc.draw_outline((0, 0), self.size, top=False, right=False, left=False)

    def destroy(self) -> None:
        self._subscription.close()
        self._view.follow(None)
        super().destroy()

    def _model_selected(self, index: int) -> None:
        # The model's default variant, which, for now, is the base model. The other settings are
        # kept; a port's joystick or CD32 gamepad becomes the model's (model_edit).
        model_id = self.model_choice.item_data(index)
        if model_id != self.config.base_model.id:
            self._apply(model_edit(self.config, model_id))

    @staticmethod
    def _normalized_path(path: str) -> str:
        return os.path.realpath(path) if path else ""

    def _variant_is_current(self, variant) -> bool:
        model = self.config.base_model
        current = self._normalized_path(self.config.get("kickstart_rom_file") or "")
        if variant.kickstart_ids:
            path = find_rom(variant.kickstart_ids)
            if not path or self._normalized_path(path) != current:
                return False
            expected = dict(variant.values)
        else:
            base_path = find_rom(MODEL_ROMS[model.id].kickstart)
            if current and (not base_path or
                            self._normalized_path(base_path) != current):
                return False
            expected = {
                key: model.values.get(key) or ""
                for key in ("chipmem_size", "bogomem_size")
            }
        return all((self.config.get(key) or "") == value
                   for key, value in expected.items())

    def _variant_selected(self, index: int) -> None:
        model = self.config.base_model
        variants = model_variants(model)
        if index < 0 or index >= len(variants):
            return
        variant = variants[index]
        if self._variant_is_current(variant):
            return
        if not variant.kickstart_ids and not variant.values:
            # The base variant: the model's own defaults (Kickstart and memory reverted).
            base = [
                UAEOption("kickstart_rom_file").revert_edit(self.config),
                UAEOption("chipmem_size").revert_edit(self.config),
                UAEOption("bogomem_size").revert_edit(self.config),
            ]
            self._apply(Edit.combine(model_edit(self.config, model.id), *base))
            return
        edits: list[Edit] = []
        if variant.kickstart_ids:
            path = find_rom(variant.kickstart_ids)
            if not path:
                self.window.show_message("The variant's Kickstart ROM was not found.")
                return
            edits.append(option_edit(self.config, "kickstart_rom_file", path))
        for key, value in variant.values:
            edits.append(option_edit(self.config, key, value))
        self._apply(Edit.combine(*edits))

    def _standard_selected(self, index: int) -> None:
        self._apply(self.standard.edit(self.config, VIDEO_STANDARDS[index]))

    def _apply(self, edit: Edit) -> None:
        """A refused edit changes nothing, and its reason is shown, as in a row."""
        try:
            self.config.apply(edit)
        except EditUnavailable as e:
            logger.info("Edit %r refused: %s", edit, e.reason)
            self.window.show_message(e.reason)

    def on_refresh(self) -> None:
        model = self.config.base_model
        index = self.model_choice.find_index_by_data(model.id)
        if index is not None:
            self.model_choice.set_index(index)
        variant_list = model_variants(model)
        variants = [Item(v.description, data=v.description) for v in variant_list]
        if not same_items(variants, self.variant_choice.items):
            self.variant_choice.set_items(variants)
        chosen = 0
        for i, variant in enumerate(variant_list):
            if self._variant_is_current(variant):
                chosen = i
                break
        self.variant_choice.set_index(chosen)
        self.standard_choice.set_index(VIDEO_STANDARDS.index(self.standard.get(self.config)))
        # The model and its variant change everything; the video standard is an option.
        model_edit = Edit(base_model=model.id)
        model_enabled = self.config.check(model_edit) is None
        self.model_choice.set_enabled(model_enabled)
        self.variant_choice.set_enabled(model_enabled)
        standard_edit = self.standard.revert_edit(self.config)
        self.standard_choice.set_enabled(self.config.check(standard_edit) is None)
