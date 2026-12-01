/*
 *     Copyright (C) 2026  AlphaLemuroid / LibretroDroid
 *
 *     This program is free software: you can redistribute it and/or modify
 *     it under the terms of the GNU General Public License as published by
 *     the Free Software Foundation, either version 3 of the License, or
 *     (at your option) any later version.
 */

package com.swordfish.libretrodroid

data class SevenZipEntryInfo(
    @JvmField val name: String = "",
    @JvmField val size: Long = 0L,
    @JvmField val crc: Long = -1L,
    @JvmField val isDirectory: Boolean = false,
) {
    constructor() : this("", 0L, -1L, false)
}
